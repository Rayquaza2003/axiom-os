// Thin SQLite wrapper: errors throw, parameters bind by position.
#pragma once
#include <sqlite3.h>

#include <filesystem>
#include <variant>

#include "util.hpp"

namespace ax {

/// A dynamically typed SQL parameter (for queries built at run time).
using Val = std::variant<std::nullptr_t, int64_t, double, std::string>;

class Stmt {
    sqlite3* db;
    sqlite3_stmt* st = nullptr;

    void check(int rc) const {
        if (rc != SQLITE_OK) fail("sqlite: {}", sqlite3_errmsg(db));
    }

public:
    Stmt(sqlite3* d, std::string_view sql) : db(d) {
        check(sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &st, nullptr));
    }
    Stmt(Stmt&& o) noexcept : db(o.db), st(std::exchange(o.st, nullptr)) {}
    Stmt(const Stmt&) = delete;
    ~Stmt() { sqlite3_finalize(st); }

    void bind(int i, std::nullptr_t) { check(sqlite3_bind_null(st, i)); }
    void bind(int i, int64_t v) { check(sqlite3_bind_int64(st, i, v)); }
    void bind(int i, int v) { bind(i, int64_t(v)); }
    void bind(int i, size_t v) { bind(i, int64_t(v)); }
    void bind(int i, double v) { check(sqlite3_bind_double(st, i, v)); }
    void bind(int i, std::string_view v) {
        check(sqlite3_bind_text(st, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT));
    }
    void bind(int i, const std::string& v) { bind(i, std::string_view(v)); }
    void bind(int i, const char* v) { bind(i, std::string_view(v)); }
    void bind(int i, const Bytes& v) {
        check(sqlite3_bind_blob(st, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT));
    }
    void bind(int i, const std::optional<std::string>& v) {
        if (v) bind(i, *v);
        else bind(i, nullptr);
    }
    void bind(int i, const Val& v) {
        std::visit([&](auto& x) { bind(i, x); }, v);
    }
    template <class... A>
    Stmt& args(const A&... a) {
        sqlite3_reset(st);
        int i = 0;
        (bind(++i, a), ...);
        return *this;
    }
    Stmt& args_list(const std::vector<Val>& v) {
        sqlite3_reset(st);
        for (size_t i = 0; i < v.size(); i++) bind(static_cast<int>(i + 1), v[i]);
        return *this;
    }
    /// True while a row is available.
    bool step() {
        int rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        fail("sqlite: {}", sqlite3_errmsg(db));
    }
    bool null(int i) const { return sqlite3_column_type(st, i) == SQLITE_NULL; }
    int64_t i64(int i) const { return sqlite3_column_int64(st, i); }
    double f64(int i) const { return sqlite3_column_double(st, i); }
    std::string text(int i) const {
        auto p = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
        return p ? std::string(p, sqlite3_column_bytes(st, i)) : std::string();
    }
    Bytes blob(int i) const {
        auto p = static_cast<const uint8_t*>(sqlite3_column_blob(st, i));
        return p ? Bytes(p, p + sqlite3_column_bytes(st, i)) : Bytes();
    }
    std::optional<std::string> opt_text(int i) const { return null(i) ? std::nullopt : std::optional(text(i)); }
};

class Db {
    sqlite3* h = nullptr;

public:
    /// Waits up to 5 s for another connection's lock, as rusqlite did.
    explicit Db(const std::filesystem::path& p) {
        if (sqlite3_open(p.c_str(), &h) != SQLITE_OK) {
            std::string e = h ? sqlite3_errmsg(h) : "out of memory";
            sqlite3_close(h);
            fail("{}: {}", p.string(), e);
        }
        sqlite3_busy_timeout(h, 5000);
    }
    Db(Db&& o) noexcept : h(std::exchange(o.h, nullptr)) {}
    Db& operator=(Db&& o) noexcept {
        if (this != &o) {
            sqlite3_close_v2(h);
            h = std::exchange(o.h, nullptr);
        }
        return *this;
    }
    Db(const Db&) = delete;
    ~Db() { sqlite3_close_v2(h); }

    void exec(std::string_view sql) const {
        char* err = nullptr;
        if (sqlite3_exec(h, std::string(sql).c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
            std::string e = err ? err : sqlite3_errmsg(h);
            sqlite3_free(err);
            fail("sqlite: {}", e);
        }
    }
    Stmt prep(std::string_view sql) const { return Stmt(h, sql); }
    /// Runs a statement; returns the rows it changed.
    template <class... A>
    int run(std::string_view sql, const A&... a) const {
        auto st = prep(sql);
        st.args(a...);
        while (st.step()) {
        }
        return sqlite3_changes(h);
    }
    /// True when the query returns a row.
    template <class... A>
    bool exists(std::string_view sql, const A&... a) const {
        auto st = prep(sql);
        return st.args(a...).step();
    }
    template <class... A>
    std::optional<std::string> text(std::string_view sql, const A&... a) const {
        auto st = prep(sql);
        if (!st.args(a...).step() || st.null(0)) return std::nullopt;
        return st.text(0);
    }
    template <class... A>
    std::optional<double> f64(std::string_view sql, const A&... a) const {
        auto st = prep(sql);
        if (!st.args(a...).step() || st.null(0)) return std::nullopt;
        return st.f64(0);
    }
    template <class... A>
    std::optional<int64_t> i64(std::string_view sql, const A&... a) const {
        auto st = prep(sql);
        if (!st.args(a...).step() || st.null(0)) return std::nullopt;
        return st.i64(0);
    }
    template <class... A>
    std::vector<std::string> texts(std::string_view sql, const A&... a) const {
        auto st = prep(sql);
        st.args(a...);
        std::vector<std::string> v;
        while (st.step()) v.push_back(st.text(0));
        return v;
    }
    int64_t last_rowid() const { return sqlite3_last_insert_rowid(h); }
};

}  // namespace ax
