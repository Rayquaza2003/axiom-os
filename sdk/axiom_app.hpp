// SDK for Axiom apps (header-only). `call` works the same in a native app (JSON lines over stdin/stdout, so
// the app must not print anything else to stdout) and in a wasm32 app (the `axiom.call` / `axiom.reply`
// imports; export `extern "C" void run()`).
//
// Every call is checked against the capabilities the user granted at install; a denial throws `axiom::Denied`.
#pragma once
#include <nlohmann/json.hpp>

#include <atomic>
#include <stdexcept>
#include <string>

#ifndef __wasm32__
#include <iostream>
#endif

namespace axiom {

using json = nlohmann::json;

struct Denied : std::runtime_error {
    using std::runtime_error::runtime_error;
};

namespace detail {
#ifdef __wasm32__
extern "C" {
__attribute__((import_module("axiom"), import_name("call"))) unsigned axiom_call(const char* ptr, unsigned len);
__attribute__((import_module("axiom"), import_name("reply"))) void axiom_reply(char* ptr);
}
inline std::string transport(const std::string& req) {
    // the host reads `len` bytes at `ptr`, then writes exactly the returned length into `buf`
    std::string buf(axiom_call(req.data(), static_cast<unsigned>(req.size())), '\0');
    axiom_reply(buf.data());
    return buf;
}
#else
inline std::string transport(const std::string& req) {
    std::cout << req << '\n' << std::flush;
    std::string line;
    if (!std::getline(std::cin, line)) throw std::runtime_error("broker closed the connection");
    return line;
}
#endif
}  // namespace detail

/// The `ok` value of a broker reply; throws `Denied` with the broker's error message.
inline json parse_reply(const std::string& line) {
    auto v = json::parse(line, nullptr, false);
    if (v.is_discarded()) throw std::runtime_error("bad reply from broker");
    if (v.contains("error")) throw Denied(v["error"].is_string() ? v["error"].get<std::string>() : "error");
    return v.value("ok", json());
}

inline json call(const std::string& name, json args) {
    static std::atomic<uint64_t> next{1};
    json req = {{"id", next++}, {"call", name}, {"args", std::move(args)}};
    return parse_reply(detail::transport(req.dump()));
}

inline void log(const std::string& msg) {
    try {
        call("log", {{"msg", msg}});
    } catch (...) {
    }
}

/// Needs `search` (or `search:tag=<t>`). Returns `[{id, title, score, text}]`.
inline json search(const std::string& q) {
    return call("search", {{"q", q}});
}

/// Needs `tag` (or `tag:tag=<t>`). `obj` is a path or id prefix.
inline json tag(const std::string& obj, const std::string& t) {
    return call("tag", {{"obj", obj}, {"tag", t}});
}

/// Needs `generate` (expires an hour after it was granted).
inline std::string generate(const std::string& prompt) {
    auto v = call("generate", {{"prompt", prompt}});
    return v.is_string() ? v.get<std::string>() : "";
}

/// Needs `egress:<host>`, and the egress firewall must also approve.
inline json fetch(const std::string& url, json payload) {
    return call("fetch", {{"url", url}, {"payload", std::move(payload)}});
}

}  // namespace axiom
