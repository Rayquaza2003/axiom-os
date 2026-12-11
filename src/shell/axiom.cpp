// axiom: the command line.
#include <qrcodegen.hpp>
#include <unistd.h>

#include <CLI/CLI.hpp>
#include <ctime>
#include <iostream>
#include <thread>

#include "mesh/mesh.hpp"
#include "shell/shell.hpp"

extern char** environ;

using namespace ax;

static std::string local_time(double ts, const char* fmt) {
    time_t t = static_cast<time_t>(ts);
    tm lt{};
    localtime_r(&t, &lt);
    char buf[64];
    strftime(buf, sizeof buf, fmt, &lt);
    return buf;
}

static std::string debug_tags(const std::vector<std::string>& tags) {
    std::vector<std::string> v;
    for (auto& t : tags) v.push_back(q(t));
    return "[" + join(v, ", ") + "]";
}

static Approve cli_approve() {
    if (!isatty(STDIN_FILENO)) return {};
    return [](const std::string& dest, const std::string& kind, size_t n, const std::string& preview) -> std::string {
        std::cerr << std::format("Allow {} egress of {}B to {}?\n  {}\n[y/N/always] ", kind, n, dest, preview) << std::flush;
        std::string s;
        std::getline(std::cin, s);
        auto a = lower(trim(s));
        return a.empty() ? "n" : a;
    };
}

/// Dense1x2: two QR rows per text line, dark modules drawn.
static std::string qr(const std::string& text) {
    auto code = qrcodegen::QrCode::encodeText(text.c_str(), qrcodegen::QrCode::Ecc::MEDIUM);
    int n = code.getSize(), quiet = 4;
    auto dark = [&](int x, int y) { return x >= 0 && y >= 0 && x < n && y < n && code.getModule(x, y); };
    std::string out;
    for (int y = -quiet; y < n + quiet; y += 2) {
        for (int x = -quiet; x < n + quiet; x++) {
            bool top = dark(x, y), bottom = dark(x, y + 1);
            out += top && bottom ? "█" : top ? "▀" : bottom ? "▄" : " ";
        }
        if (y + 2 < n + quiet) out += "\n";
    }
    return out;
}

/// Runs without opening the store or a backend, so it works while no model server is reachable.
static void daemon_cmd(const std::string& action, const std::optional<std::string>& name_opt, const std::string& tier_name) {
    auto home = platform::home();
    auto name = [&] {
        if (!name_opt) fail("client name required");
        return *name_opt;
    };
    if (action == "status") {
        auto s = daemon::status(home);
        if (!s) fail("axion is not running (run `axion`, or `axiom daemon install`)");
        auto api = jstr(jget(*s, "http"));
        std::cout << std::format("axion up {:.0f}s, embedding dim {}, LLM {}, API {}\n", jf64(jget(*s, "uptime_s")).value_or(0), jget(*s, "dim").dump(),
                                 jget(*s, "llm") == true ? "on" : "off", api ? "http://" + *api + "/v1" : "off");
        if (auto b = jstr(jget(*s, "backend")); b && !b->empty()) std::cout << *b << "\n";
        auto& qd = jget(*s, "queued");
        std::cout << std::format("queued now: realtime {}, interactive {}, background {}\n", jget(qd, "realtime").dump(), jget(qd, "interactive").dump(),
                                 jget(qd, "background").dump());
        std::cout << "recent jobs        jobs   wait p50   wait p95   run total\n";
        for (auto t : {"realtime", "interactive", "background"}) {
            auto& r = J(*s, "recent", t);
            auto f = [&](const char* k) { return daemon::fmt_secs(jf64(jget(r, k)).value_or(0)); };
            auto n = ju64(jget(r, "jobs")).value_or(0);
            if (n == 0) std::cout << std::format("  {:<13} {:>8}\n", t, 0);
            else std::cout << std::format("  {:<13} {:>8} {:>10} {:>10} {:>11}\n", t, n, f("wait_p50"), f("wait_p95"), f("run_s"));
        }
        std::vector<std::string> clients;
        if (auto& c = jget(*s, "clients"); c.is_object())
            for (auto& [k, v] : c.items()) {
                auto n = ju64(jget(v, "requests")).value_or(0);
                clients.push_back(std::format("{} {} request{} in {}", k, n, n == 1 ? "" : "s", daemon::fmt_secs(jf64(jget(v, "seconds")).value_or(0))));
            }
        std::cout << "clients: " << (clients.empty() ? "none" : join(clients, ", ")) << "\n";
    } else if (action == "install") {
        auto exe = platform::current_exe().parent_path() / "axion";
        if (!platform::exists(exe)) fail("{} not found (run `cmake --build build`)", exe.string());
        // launchd starts in /, so the home is pinned as an absolute path
        std::vector<std::pair<std::string, std::string>> env;
        for (char** e = environ; *e; e++) {
            std::string kv = *e;
            auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            auto k = kv.substr(0, eq);
            if (k.starts_with("AXIOM_") && k != "AXIOM_HOME") env.emplace_back(k, kv.substr(eq + 1));
        }
        std::sort(env.begin(), env.end());
        env.emplace_back("AXIOM_HOME", platform::abspath(home).string());
        auto plist = platform::service_install(daemon::LABEL, exe, env, home / "axion.log");
        std::vector<std::string> keys;
        for (auto& [k, _] : env) keys.push_back(k);
        std::cout << std::format("installed {} (starts at login, restarts if it stops)\nsettings copied: {}\n", plist.string(),
                                 keys.empty() ? "none (defaults)" : join(keys, ", "));
        // launchd reports success even when the program cannot run, so wait for axion to answer
        for (int i = 0; i < 40; i++) {
            try {
                if (daemon::status(home)) {
                    std::cout << "axion is running\n";
                    return;
                }
            } catch (const std::exception&) {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        std::string log;
        try {
            auto all = str(platform::read_file(home / "axion.log"));
            auto lines = split(trim(all), "\n");
            log = lines.empty() || lines.back().empty() ? "(empty)" : std::string(lines.back());
        } catch (const std::exception&) {
            log = "(none)";
        }
        // an empty log means the program never ran its first line: macOS held it (a privacy prompt for the folder
        // it lives in, such as ~/Desktop, or a first-launch check)
        fail("axion did not answer within 20 s; launchd keeps restarting it. Last log line ({}): {}\n"
             "If the log is empty, check for a macOS prompt asking whether axion may access its folder. "
             "`axiom daemon uninstall` removes it",
             (home / "axion.log").string(), log);
    } else if (action == "uninstall") {
        std::cout << (platform::service_uninstall(daemon::LABEL) ? "uninstalled" : "not installed") << "\n";
    } else if (action == "key") {
        uint8_t tier = tier_name == "realtime" ? REALTIME : tier_name == "background" ? BACKGROUND : INTERACTIVE;
        auto key = daemon::issue_key(home, name(), tier);
        std::string api = daemon::http_addr();
        if (auto s = daemon::status(home))
            if (auto h = jstr(jget(*s, "http"))) api = *h;
        std::cout << key << "\n(shown once) For OpenAI-compatible tools: base URL http://" << api << "/v1, this as the API key.\n";
    } else if (action == "revoke") {
        if (!daemon::revoke_key(home, name())) fail("{} has no API key", name());
    }
}

static int run(int argc, char** argv) {
    CLI::App cli{"AI-native personal OS layer", "axiom"};
    cli.require_subcommand(1);
    auto member = [](std::initializer_list<const char*> v) { return CLI::IsMember(std::vector<std::string>(v.begin(), v.end())); };

    std::string dir, obj, tag, action, label = "manual", tier = "interactive";
    std::optional<std::string> project, cloud, name, value, file, workload;
    std::vector<std::string> words, rest;
    bool save = false, speak = false, jobs = false, all = false, watch = false;
    double secs = 2.0, bench_secs = 20.0;

    auto* imp = cli.add_subcommand("import", "Index a folder of text files");
    imp->add_option("dir", dir)->required();
    imp->add_option("--project", project);
    auto* ask = cli.add_subcommand("ask", "Ask a question, e.g. \"summarize Q3 docs\"");
    ask->add_option("query", words);
    ask->add_option("--cloud", cloud, "Send context to this URL as model-context egress (needs budget + approval)");
    ask->add_flag("--save", save, "Save the answer as an object derived from its sources");
    ask->add_flag("--speak", speak, "Read the answer aloud");
    auto* tagc = cli.add_subcommand("tag", "Tag an object (path or id prefix)");
    tagc->add_option("obj", obj)->required();
    tagc->add_option("tag", tag)->required();
    auto* untag = cli.add_subcommand("untag", "Remove a tag (the deletion syncs to paired devices)");
    untag->add_option("obj", obj)->required();
    untag->add_option("tag", tag)->required();
    auto* ws = cli.add_subcommand("ws", "Workspaces are saved queries; `ws open` with no name reopens the active one (it roams with the mesh)");
    ws->add_option("action", action)->required()->check(member({"save", "open", "list"}));
    ws->add_option("name", name);
    ws->add_option("query", words);
    auto* clip = cli.add_subcommand("clip", "Universal clipboard: push the host clipboard into the mesh, pull the newest one back");
    clip->add_option("action", action)->required()->check(member({"push", "pull", "show"}));
    auto* brief = cli.add_subcommand("brief", "Daily briefing");
    brief->add_flag("--speak", speak);
    auto* snap = cli.add_subcommand("snapshot", "Snapshot the store");
    snap->add_option("label", label);
    auto* rollback = cli.add_subcommand("rollback", "Roll back to a snapshot file (default: latest)");
    rollback->add_option("file", file);
    auto* egress = cli.add_subcommand("egress", "Egress firewall: log | allow DEST | budget BYTES");
    egress->add_option("action", action)->required()->check(member({"log", "allow", "budget"}));
    egress->add_option("value", value);
    auto* tui = cli.add_subcommand("tui", "Interactive terminal UI");
    auto* mesh_c = cli.add_subcommand("mesh", "Device mesh: key | join HEX | serve ADDR|relay://HOST:PORT [--jobs] | sync ADDR[,ADDR..] | relay ADDR");
    mesh_c->add_option("action", action)->required()->check(member({"key", "join", "serve", "sync", "relay"}));
    mesh_c->add_option("value", value);
    mesh_c->add_flag("--jobs", jobs, "serve: also run embed/generate/speak jobs for paired devices");
    auto* app = cli.add_subcommand("app", "Sandboxed apps: install DIR | run NAME [ARGS..] | list | revoke NAME [CAP] | sign DIR | trust KEY");
    app->add_option("action", action)->required()->check(member({"install", "run", "list", "revoke", "sign", "trust"}));
    app->add_option("name", name);
    app->add_option("rest", rest);
    auto* dmn = cli.add_subcommand("daemon", "System AI service (axion): status | install | uninstall | key NAME [--tier T] | revoke NAME");
    dmn->add_option("action", action)->required()->check(member({"status", "install", "uninstall", "key", "revoke"}));
    dmn->add_option("name", name);
    dmn->add_option("--tier", tier, "key: NRM tier for this client's requests (background for bots and bulk jobs)")
        ->check(member({"realtime", "interactive", "background"}))
        ->capture_default_str();
    auto* mon = cli.add_subcommand("monitor",
                                   "AI activity: which processes run local AI and their GPU, CPU, memory and Neural Engine use (cloud AI apps "
                                   "run elsewhere and do not show)");
    mon->add_option("secs", secs, "Measurement window in seconds")->capture_default_str();
    mon->add_flag("--all", all, "Also list every other process that used the GPU");
    mon->add_flag("--watch", watch, "Refresh until interrupted");
    auto* bench = cli.add_subcommand("bench",
                                     "Measure: latency of small interactive AI requests under background AI load, sent straight to the model "
                                     "server versus through axion (needs AXIOM_EMBED_MODEL and/or AXIOM_LLM_MODEL)");
    bench->add_option("workload", workload, "Workload to run (default: every one the configured models allow)")->check(member({"embed", "generate"}));
    bench->add_option("--secs", bench_secs, "Seconds per loaded phase")->capture_default_str();

    CLI11_PARSE(cli, argc, argv);

    if (*dmn) {
        daemon_cmd(action, name, tier);
        return 0;
    }
    if (*bench) {
        auto home = platform::home();
        auto backend = default_backend(home);
        auto want = [&](const char* k) { return !workload || *workload == k; };
        std::vector<const bench::Workload*> wl;
        if (const char* m = std::getenv("AXIOM_EMBED_MODEL"); want("embed") && m && *m) wl.push_back(&bench::EMBED);
        if (want("generate") && backend->has_llm()) wl.push_back(&bench::GENERATE);
        if (wl.empty())
            fail("nothing to measure: the embed workload needs AXIOM_EMBED_MODEL, the generate workload AXIOM_LLM_MODEL "
                 "(offline inference has no contention to measure)");
        auto results = bench::run(home, backend, wl, bench_secs, [](const std::string& m) { std::cerr << m << "\n"; });
        for (size_t i = 0; i < wl.size(); i++) std::cout << bench::render(*wl[i], results[i]) << "\n";
        return 0;
    }
    if (*mon) {
        auto a = monitor::sample();
        while (true) {
            std::this_thread::sleep_for(std::chrono::duration<double>(std::max(secs, 0.1)));
            auto b = monitor::sample();
            auto text = monitor::render(monitor::report(a, b, all));
            if (!watch) {
                std::cout << text << "\n";
                return 0;
            }
            std::cout << "\x1b[2J\x1b[H" << text << "\n" << std::flush;
            a = b;
        }
    }

    bool needs_approval = (*ask && cloud) || (*app && action == "run");
    auto ax = Axiom::open_default(needs_approval ? cli_approve() : Approve{});
    double now = platform::now();
    auto need = [&]() -> std::string {
        if (!value) fail("argument required");
        return *value;
    };

    if (*imp) {
        std::cout << "imported " << ax.import(dir, project) << " files\n";
    } else if (*ask) {
        auto [r, text] = ax.ask(join(words, " "), now, cloud, save);
        std::cout << std::format("[{}, confidence {:.2f}, tags {}]\n{}\n", mode_name(r.mode), r.plan.confidence, debug_tags(r.plan.tags), text);
        if (speak) ax.speak(text);
    } else if (*tagc) {
        ax.store.tag(ax.store.resolve(obj), tag, 1.0, "user");
    } else if (*untag) {
        if (!ax.store.untag(ax.store.resolve(obj), tag)) fail("{} is not tagged {}", obj, q(tag));
    } else if (*ws) {
        if (action == "save") {
            if (!name) fail("workspace name required");
            ax.save_workspace(*name, join(words, " "));
        } else if (action == "open") {
            auto [n, text] = ax.open_workspace(name, now);
            std::cout << "[" << n << "]\n" << text << "\n";
        } else {
            auto active = ax.active_workspace();
            for (auto& [n, query] : ax.workspaces()) std::cout << (active == n ? "* " : "  ") << n << ": " << query << "\n";
        }
    } else if (*brief) {
        auto text = ax.brief(now);
        std::cout << text << "\n";
        if (speak) ax.speak(text);
    } else if (*clip) {
        if (action == "push") {
            std::cout << "pushed " << ax.clip_push(platform::clipboard_get(), now).substr(0, 12) << "\n";
        } else if (action == "pull") {
            auto text = ax.clip_current();
            if (!text) fail("mesh clipboard is empty");
            platform::clipboard_set(*text);
            std::cout << "pulled " << text->size() << " bytes\n";
        } else {
            std::cout << ax.clip_current().value_or("") << "\n";
        }
    } else if (*snap) {
        std::cout << ax.store.snapshot(label).string() << "\n";
    } else if (*rollback) {
        Path s;
        if (file) {
            s = *file;
        } else {
            auto all_snaps = ax.store.snapshots();
            if (all_snaps.empty()) fail("no snapshots");
            s = all_snaps.back();
        }
        ax.store.rollback(s);
        std::cout << "rolled back to " << s.string() << "\n";
    } else if (*egress) {
        if (action == "log") {
            for (auto& r : ax.egress.log())
                std::cout << std::format("{} {:<5} {} {}B {} {}\n", local_time(r.ts, "%F %T"), r.decision, r.kind, r.bytes, r.dest, r.reason);
        } else if (action == "allow") {
            if (!value) fail("destination required");
            ax.egress.allow(*value);
        } else {
            if (!value) fail("bytes required");
            ax.egress.set_setting("budget_model_context", std::to_string(std::stoull(*value)));
        }
    } else if (*tui) {
        tui::run(ax);
    } else if (*mesh_c) {
        auto log = [&](const std::string& peer, const mesh::Stats* st, const std::string& err) {
            if (st) {
                ax.egress.record(peer, "mesh", 0, "allow", st->debug());
                std::cout << "synced: " << st->debug() << std::endl;
            } else {
                ax.egress.record(peer, "mesh", 0, "deny", err);
                std::cerr << "rejected: " << err << std::endl;
            }
        };
        if (action == "key") {
            auto h = mesh::key_to_hex(mesh::load_or_create_key(ax.home));
            if (isatty(STDOUT_FILENO)) std::cout << qr(h) << "\n";
            std::cout << h << "\n(secret: enter it on the other device with `axiom mesh join`, or scan the code)\n";
        } else if (action == "join") {
            mesh::join(ax.home, need());
        } else if (action == "sync") {
            auto addr = need();
            auto key = mesh::load_or_create_key(ax.home);
            auto st = mesh::sync(addr, ax.store, key);
            ax.egress.record(addr, "mesh", 0, "allow", st.debug());
            std::cout << "synced with " << addr << ": " << st.debug() << "\n";
        } else if (action == "serve") {
            auto addr = need();
            auto key = mesh::load_or_create_key(ax.home);
            Nrm* nrm = jobs ? &ax.nrm : nullptr;
            if (addr.starts_with("relay://")) {
                std::cerr << "waiting for peers at " << addr << std::endl;
                while (true) {
                    try {
                        if (auto st = mesh::serve_relay(addr, ax.store, key, nrm, std::chrono::seconds(25))) log(addr, &*st, "");
                    } catch (const std::exception& e) {
                        log(addr, nullptr, e.what());
                        std::this_thread::sleep_for(std::chrono::seconds(5));
                    }
                }
            }
            auto l = platform::listen(addr);
            std::cerr << "listening on " << l.local_addr() << std::endl;
            while (true) {
                try {
                    auto st = mesh::serve_one(l, ax.store, key, nrm);
                    log("mesh-peer", &st, "");
                } catch (const std::exception& e) {
                    log("mesh-peer", nullptr, e.what());
                }
            }
        } else {
            auto l = platform::listen(need());
            std::cerr << "relaying on " << l.local_addr() << " (sees only ciphertext)" << std::endl;
            mesh::relay(l);
        }
    } else if (*app) {
        auto name_or = [&] {
            if (!name) fail("app name or directory required");
            return *name;
        };
        if (action == "install") {
            auto ask_cap = [](const std::string& a, const std::string& cap) {
                if (!isatty(STDIN_FILENO)) return false;
                std::cerr << std::format("Grant app {} the capability {}? [y/N] ", q(a), q(cap)) << std::flush;
                std::string s;
                std::getline(std::cin, s);
                return lower(trim(s)) == "y";
            };
            auto [n, got] = apps::install(ax, name_or(), ask_cap);
            std::cout << "installed " << n << "; granted: " << (got.empty() ? "nothing" : join(got, ", ")) << "\n";
        } else if (action == "run") {
            auto r = apps::run(ax, name_or(), rest, now, std::chrono::seconds(300));
            for (auto& l : r.log) std::cout << l << "\n";
            for (auto& [c, ok] : r.calls) std::cerr << "[" << (ok ? "allowed" : "denied") << "] " << c << "\n";
            std::cout << std::flush;
            std::exit(r.exit.value_or(1));
        } else if (action == "list") {
            for (auto& a : apps::list(ax.home))
                std::cout << std::format("{}: granted [{}] requires [{}] publisher {}\n", a.name, join(a.granted, ", "), join(a.required, ", "),
                                         a.publisher.value_or("(unsigned)"));
        } else if (action == "sign") {
            std::cout << "signed by " << apps::sign(ax.home, name_or()) << "\n";
        } else if (action == "trust") {
            apps::trust(ax.home, name_or());
        } else {
            std::optional<std::string> cap;
            if (!rest.empty()) cap = rest[0];
            std::cout << "revoked " << apps::revoke(ax.home, name_or(), cap) << " grant(s)\n";
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
