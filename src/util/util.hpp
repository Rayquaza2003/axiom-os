// Shared helpers: errors, JSON lookups that behave like serde_json's (a missing key reads as null), Rust-style
// channels, UTF-8 string helpers, hex.
#pragma once
#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ax {

using json = nlohmann::json;
using Bytes = std::vector<uint8_t>;

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

template <class... A>
[[noreturn]] void fail(std::format_string<A...> f, A&&... a) {
    throw Error(std::format(f, std::forward<A>(a)...));
}

// --- JSON -------------------------------------------------------------------------------------

inline const json& null_json() {
    static const json n;
    return n;
}

/// `v[k]` without inserting or throwing: null for a missing key, an out-of-range index or a wrong type.
inline const json& jget(const json& v, std::string_view k) {
    if (!v.is_object()) return null_json();
    auto it = v.find(k);
    return it == v.end() ? null_json() : *it;
}
inline const json& jget(const json& v, size_t i) {
    return v.is_array() && i < v.size() ? v[i] : null_json();
}
template <class K, class... R>
const json& J(const json& v, K k, R... rest) {
    const json* p;
    if constexpr (std::is_integral_v<K>) p = &jget(v, static_cast<size_t>(k));
    else p = &jget(v, std::string_view(k));
    if constexpr (sizeof...(rest) == 0) return *p;
    else return J(*p, rest...);
}

inline std::optional<std::string> jstr(const json& v) {
    return v.is_string() ? std::optional(v.get<std::string>()) : std::nullopt;
}
inline std::string jstr_or(const json& v, std::string_view d) {
    return v.is_string() ? v.get<std::string>() : std::string(d);
}
inline std::optional<uint64_t> ju64(const json& v) {
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer() && v.get<int64_t>() >= 0) return static_cast<uint64_t>(v.get<int64_t>());
    return std::nullopt;
}
inline std::optional<double> jf64(const json& v) {
    return v.is_number() ? std::optional(v.get<double>()) : std::nullopt;
}
inline json parse_json(std::string_view s) {
    return json::parse(s.begin(), s.end());
}
inline std::optional<json> try_parse_json(std::string_view s) {
    auto v = json::parse(s.begin(), s.end(), nullptr, false);
    if (v.is_discarded()) return std::nullopt;
    return v;
}

// --- strings ------------------------------------------------------------------------------------

/// Length of the longest valid UTF-8 prefix of `s`.
inline size_t utf8_valid_up_to(std::string_view s) {
    size_t i = 0, n = s.size();
    while (i < n) {
        auto c = static_cast<unsigned char>(s[i]);
        size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > n) return i;
        uint32_t cp = len == 1 ? c : len == 2 ? c & 0x1f : len == 3 ? c & 0x0f : c & 0x07;
        for (size_t k = 1; k < len; k++) {
            auto d = static_cast<unsigned char>(s[i + k]);
            if ((d >> 6) != 2) return i;
            cp = cp << 6 | (d & 0x3f);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && (cp < 0x800 || (cp >= 0xd800 && cp < 0xe000))) ||
            (len == 4 && (cp < 0x10000 || cp > 0x10ffff)))
            return i;
        i += len;
    }
    return n;
}
inline bool is_utf8(std::string_view s) {
    return utf8_valid_up_to(s) == s.size();
}
/// Largest char boundary at or below `n` (Rust's `floor_char_boundary`).
inline size_t floor_boundary(std::string_view s, size_t n) {
    if (n >= s.size()) return s.size();
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xc0) == 0x80) n--;
    return n;
}
/// First `n` characters (code points) of UTF-8 `s`.
inline std::string take_chars(std::string_view s, size_t n) {
    size_t i = 0;
    for (; i < s.size() && n > 0; n--) {
        i++;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xc0) == 0x80) i++;
    }
    return std::string(s.substr(0, i));
}
/// Invalid bytes become U+FFFD, like `String::from_utf8_lossy`.
inline std::string lossy(std::string_view s) {
    std::string out;
    while (!s.empty()) {
        size_t ok = utf8_valid_up_to(s);
        out += s.substr(0, ok);
        if (ok == s.size()) break;
        out += "\xEF\xBF\xBD";
        s.remove_prefix(ok + 1);
    }
    return out;
}
inline bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}
inline std::string_view trim(std::string_view s) {
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}
/// ponytail: ASCII lowercase; non-ASCII letters keep their case (Rust lowercased all of Unicode).
inline std::string lower(std::string_view s) {
    std::string o(s);
    for (auto& c : o)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return o;
}
inline std::vector<std::string_view> split(std::string_view s, std::string_view sep) {
    std::vector<std::string_view> out;
    size_t at = 0;
    for (size_t p; (p = s.find(sep, at)) != std::string_view::npos; at = p + sep.size()) out.push_back(s.substr(at, p - at));
    out.push_back(s.substr(at));
    return out;
}
inline std::vector<std::string> split_ws(std::string_view s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && is_space(s[i])) i++;
        size_t j = i;
        while (j < s.size() && !is_space(s[j])) j++;
        if (j > i) out.emplace_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}
inline std::string join(const std::vector<std::string>& v, std::string_view sep) {
    std::string o;
    for (size_t i = 0; i < v.size(); i++) {
        if (i) o += sep;
        o += v[i];
    }
    return o;
}
inline std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    if (from.empty()) return s;
    for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
    return s;
}
/// `s` quoted and escaped, like Rust's `{:?}` on a string.
inline std::string q(std::string_view s) {
    return json(std::string(s)).dump(-1, ' ', false, json::error_handler_t::replace);
}
inline std::string hex(const uint8_t* b, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) s += d[b[i] >> 4], s += d[b[i] & 15];
    return s;
}
inline std::string hex(const Bytes& b) {
    return hex(b.data(), b.size());
}
/// Exactly `n` bytes from `2n` hex characters (surrounding whitespace ignored).
inline Bytes unhex(std::string_view s, size_t n) {
    s = trim(s);
    if (s.size() != 2 * n) fail("expected {} hex characters", 2 * n);
    Bytes out(n);
    auto v = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        throw Error(std::string("invalid hex digit '") + c + "'");
    };
    for (size_t i = 0; i < n; i++) out[i] = static_cast<uint8_t>(v(s[2 * i]) << 4 | v(s[2 * i + 1]));
    return out;
}
inline std::string str(const Bytes& b) {
    return std::string(b.begin(), b.end());
}
inline Bytes bytes(std::string_view s) {
    return Bytes(s.begin(), s.end());
}

// --- channels -----------------------------------------------------------------------------------

/// Rust's `std::sync::mpsc`: senders are counted (the channel closes when the last one goes), and a send
/// fails once the receiver is gone, which is how a consumer tells a producer to stop.
template <class T>
class Sender;
template <class T>
class Receiver;

namespace detail {
template <class T>
struct ChanState {
    std::mutex m;
    std::condition_variable cv;
    std::deque<T> q;
    size_t senders = 1;
    bool receiver = true;
};
}  // namespace detail

template <class T>
class Sender {
    std::shared_ptr<detail::ChanState<T>> s;
    void drop() {
        if (!s) return;
        std::lock_guard l(s->m);
        if (--s->senders == 0) s->cv.notify_all();
    }

public:
    explicit Sender(std::shared_ptr<detail::ChanState<T>> st) : s(std::move(st)) {}
    Sender(const Sender& o) : s(o.s) {
        if (s) {
            std::lock_guard l(s->m);
            s->senders++;
        }
    }
    Sender(Sender&& o) noexcept : s(std::move(o.s)) {}
    Sender& operator=(Sender o) {
        drop();
        s = std::move(o.s);
        return *this;
    }
    ~Sender() { drop(); }
    /// False when the receiver is gone.
    bool send(T v) const {
        if (!s) return false;
        std::lock_guard l(s->m);
        if (!s->receiver) return false;
        s->q.push_back(std::move(v));
        s->cv.notify_one();
        return true;
    }
    /// Drops this sender now.
    void close() {
        drop();
        s.reset();
    }
};

template <class T>
class Receiver {
    std::shared_ptr<detail::ChanState<T>> s;

public:
    explicit Receiver(std::shared_ptr<detail::ChanState<T>> st) : s(std::move(st)) {}
    Receiver(Receiver&&) noexcept = default;
    Receiver& operator=(Receiver&& o) noexcept {
        close();
        s = std::move(o.s);
        return *this;
    }
    Receiver(const Receiver&) = delete;
    ~Receiver() { close(); }
    void close() {
        if (!s) return;
        std::lock_guard l(s->m);
        s->receiver = false;
        s->q.clear();
        s.reset();
    }
    /// Next value; nullopt once every sender is gone and the queue is empty.
    std::optional<T> recv() {
        std::unique_lock l(s->m);
        s->cv.wait(l, [&] { return !s->q.empty() || s->senders == 0; });
        return pop();
    }
    /// Like `recv`, but nullopt also after `d` with nothing; `closed` tells the two apart.
    template <class D>
    std::optional<T> recv_for(D d, bool* closed = nullptr) {
        std::unique_lock l(s->m);
        s->cv.wait_for(l, d, [&] { return !s->q.empty() || s->senders == 0; });
        if (closed) *closed = s->q.empty() && s->senders == 0;
        return pop();
    }
    std::optional<T> try_recv(bool* closed = nullptr) {
        std::lock_guard l(s->m);
        if (closed) *closed = s->q.empty() && s->senders == 0;
        return pop();
    }

private:
    std::optional<T> pop() {
        if (s->q.empty()) return std::nullopt;
        T v = std::move(s->q.front());
        s->q.pop_front();
        return v;
    }
};

template <class T>
std::pair<Sender<T>, Receiver<T>> channel() {
    auto s = std::make_shared<detail::ChanState<T>>();
    return {Sender<T>(s), Receiver<T>(s)};
}

/// Runs `f` when the scope ends.
template <class F>
struct Defer {
    F f;
    ~Defer() { f(); }
};
template <class F>
Defer(F) -> Defer<F>;

}  // namespace ax
