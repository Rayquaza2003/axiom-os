#include "ai.hpp"

namespace ax {

static const char* SCHEMA = R"(
create table if not exists audit(ts real, dest text, kind text, bytes integer, decision text, reason text);
create table if not exists allow(dest text primary key);
create table if not exists settings(k text primary key, v text);
)";

std::string host_key(std::string_view dest) {
    auto parts = split(dest, "://");
    auto rest = parts.back();
    return std::string(rest.substr(0, rest.find('/')));
}

Egress::Egress(const Path& path, Approve a, Transport t) : db(path), transport(std::move(t)), approve(std::move(a)) {
    db.exec(SCHEMA);
    if (!transport) transport = [](const std::string& url, const json& p) { return platform::http_json(url, &p, 120); };
}

std::string Egress::setting(const std::string& k, const std::string& def) {
    return db.text("select v from settings where k=?", k).value_or(def);
}

void Egress::set_setting(const std::string& k, const std::string& v) {
    db.run("insert or replace into settings values(?,?)", k, v);
}

void Egress::allow(const std::string& dest) {
    db.run("insert or ignore into allow values(?)", host_key(dest));
}

std::vector<AuditRow> Egress::log() {
    auto st = db.prep("select ts, dest, kind, bytes, decision, reason from audit order by rowid");
    std::vector<AuditRow> v;
    while (st.step()) v.push_back({st.f64(0), st.text(1), st.text(2), st.i64(3), st.text(4), st.text(5)});
    return v;
}

int64_t Egress::used_today(const std::string& kind) {
    return db.i64("select coalesce(sum(bytes),0) from audit where kind=? and decision='allow' and ts>=?", kind,
                  local_midnight(platform::now()))
        .value_or(0);
}

void Egress::record(const std::string& dest, const std::string& kind, size_t n, const std::string& decision, const std::string& reason) {
    db.run("insert into audit values(?,?,?,?,?,?)", platform::now(), dest, kind, static_cast<int64_t>(n), decision, reason);
}

void Egress::deny(const std::string& dest, const std::string& kind, size_t n, const std::string& reason) {
    record(dest, kind, n, "deny", reason);
    throw Denied(std::format("blocked {} egress to {}: {}", kind, dest, reason));
}

json Egress::send(const std::string& dest, const json& payload, const std::string& kind) {
    auto body = payload.dump();
    size_t n = body.size();
    bool needs_ask;
    if (kind == "model-context") {
        int64_t budget = 0;
        try {
            budget = std::stoll(setting("budget_model_context", "0"));
        } catch (const std::exception&) {
        }
        if (used_today(kind) + static_cast<int64_t>(n) > budget)
            deny(dest, kind, n, std::format("daily model-context budget {}B exceeded", budget));
        needs_ask = true;
    } else {
        needs_ask = !db.exists("select 1 from allow where dest=?", host_key(dest));
    }
    if (needs_ask) {
        auto answer = approve ? approve(dest, kind, n, take_chars(body, 200)) : "n";
        if (answer != "y" && answer != "always") deny(dest, kind, n, "not approved");
        if (answer == "always" && kind != "model-context") allow(dest);
    }
    record(dest, kind, n, "allow", "");
    return transport(dest, payload);
}

}  // namespace ax
