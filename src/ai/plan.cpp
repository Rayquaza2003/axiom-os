// Natural language -> structured query. Rules always run (dates stay rule-based: deterministic); with an LLM
// configured, `refine` lets the model pick terms and tags.
#include <chrono>
#include <ctime>
#include <regex>

#include "ai.hpp"

namespace ax {

using namespace std::chrono;

static const std::vector<std::string> STOP = {
    "docs", "doc", "documents", "document", "files", "file", "notes", "note", "my", "the", "all", "a", "an", "of",
    "from", "about", "in", "on", "for", "and", "me", "show", "find", "search", "summarize", "summarise", "summary",
    "what", "is", "are", "how", "does", "do", "with", "this", "last", "to", "give",
};

static bool stop(const std::string& w) {
    return std::find(STOP.begin(), STOP.end(), w) != STOP.end();
}

static sys_days local_day(double t) {
    time_t s = static_cast<time_t>(t);
    tm lt{};
    localtime_r(&s, &lt);
    return sys_days(year_month_day{year{lt.tm_year + 1900}, month{static_cast<unsigned>(lt.tm_mon + 1)},
                                   day{static_cast<unsigned>(lt.tm_mday)}});
}

/// Unix time of local midnight on `d`.
static double ts(sys_days d) {
    year_month_day ymd{d};
    tm x{};
    x.tm_year = static_cast<int>(ymd.year()) - 1900;
    x.tm_mon = static_cast<int>(static_cast<unsigned>(ymd.month())) - 1;
    x.tm_mday = static_cast<int>(static_cast<unsigned>(ymd.day()));
    x.tm_isdst = -1;
    return static_cast<double>(mktime(&x));
}

double local_midnight(double t, int n) {
    return ts(local_day(t) + days{n});
}

static sys_days ymd(int y, unsigned m, unsigned d) {
    return sys_days(year_month_day{year{y}, month{m}, day{d}});
}

static sys_days first_of(sys_days d) {
    year_month_day x{d};
    return sys_days(x.year() / x.month() / 1);
}

struct Span {
    double a, b;
    std::string phrase;
};

/// (start, end, matched phrase) for a time expression in lowercase `q`.
static std::optional<Span> time_span(const std::string& q, double now) {
    sys_days today = local_day(now);
    year_month_day t{today};
    int y = static_cast<int>(t.year());
    sys_days mon = today - days{(weekday{today}.c_encoding() + 6) % 7};
    std::smatch c;
    static const std::regex quarter(R"(\bq([1-4])(?:\s+(\d{4}))?\b)"), lastn(R"(\blast (\d+) days\b)");
    try {
        if (std::regex_search(q, c, quarter)) {
            unsigned qn = std::stoul(c[1]);
            std::optional<int> explicit_y;
            if (c[2].matched) explicit_y = std::stoi(c[2]);
            sys_days start = ymd(explicit_y.value_or(y), 3 * qn - 2, 1);
            if (!explicit_y && start > today) start = ymd(y - 1, 3 * qn - 2, 1);
            int sy = static_cast<int>(year_month_day{start}.year());
            sys_days end = qn == 4 ? ymd(sy + 1, 1, 1) : ymd(sy, 3 * qn + 1, 1);
            return Span{ts(start), ts(end), c[0]};
        }
        if (std::regex_search(q, c, lastn)) {
            int64_t d = std::stoll(c[1]);
            return Span{ts(today - days{d}), ts(today + days{1}), c[0]};
        }
    } catch (const std::exception&) {
        return std::nullopt;  // a number too large for a date
    }
    sys_days first_this = first_of(today), first_last = first_of(first_this - days{1}), first_next = first_of(first_this + days{32});
    const std::tuple<const char*, sys_days, sys_days> spans[] = {
        {"today", today, today + days{1}},
        {"yesterday", today - days{1}, today},
        {"this week", mon, mon + days{7}},
        {"last week", mon - days{7}, mon},
        {"this month", first_this, first_next},
        {"last month", first_last, first_this},
        {"this year", ymd(y, 1, 1), ymd(y + 1, 1, 1)},
    };
    for (auto& [p, a, b] : spans)
        if (q.find(p) != std::string::npos) return Span{ts(a), ts(b), p};
    return std::nullopt;
}

static std::string regex_escape(std::string_view s) {
    static const std::string special = R"(\^$.|?*+()[]{}-/)";
    std::string o;
    for (char ch : s) {
        if (special.find(ch) != std::string::npos) o += '\\';
        o += ch;
    }
    return o;
}

Plan plan(std::string_view q, const std::vector<std::string>& known_tags, double now) {
    auto ql = lower(q);
    auto span = time_span(ql, now);
    std::string rest = span ? replace_all(ql, span->phrase, " ") : ql;
    Plan p;
    for (auto& t : known_tags) {
        std::regex re("\\b" + regex_escape(replace_all(t, "-", " ")) + "s?\\b");
        if (std::regex_search(rest, re)) {
            rest = std::regex_replace(rest, re, " ");
            p.tags.push_back(t);
        }
    }
    static const std::regex word("[a-z0-9]+");
    for (std::sregex_iterator it(rest.begin(), rest.end(), word), end; it != end; ++it)
        if (!stop(it->str())) p.terms.push_back(it->str());
    int hits = !p.tags.empty() + span.has_value();
    p.confidence = p.terms.empty() && hits == 0 ? 0.0 : std::min(0.6 + 0.2 * hits, 1.0);
    p.summarize = ql.find("summar") != std::string::npos;
    if (span) p.t0 = span->a, p.t1 = span->b;
    return p;
}

std::string llm_prompt(std::string_view q, const std::vector<std::string>& known_tags) {
    std::vector<std::string> tags(known_tags.begin(), known_tags.begin() + std::min<size_t>(known_tags.size(), 200));
    return std::format(
        "Turn this search request into JSON: {{\"terms\": [content words to search for], \"tags\": [the known "
        "tags the request is about], \"summarize\": true or false}}. Known tags: {}. Ignore dates. Reply with JSON only.\n"
        "Request: {}",
        join(tags, ", "), q);
}

Plan refine(const Plan& base, std::string_view reply, const std::vector<std::string>& known_tags) {
    auto a = reply.find('{'), b = reply.rfind('}');
    if (a == std::string_view::npos || b == std::string_view::npos || a >= b) return base;
    auto v = try_parse_json(reply.substr(a, b - a + 1));
    if (!v) return base;
    auto strs = [&](const char* k) -> std::optional<std::vector<std::string>> {
        auto& x = jget(*v, k);
        if (!x.is_array()) return std::nullopt;
        std::vector<std::string> out;
        for (auto& e : x)
            if (e.is_string()) out.push_back(lower(e.get<std::string>()));
        return out;
    };
    auto words = strs("terms"), tags = strs("tags");
    if (!words || !tags) return base;
    Plan p = base;
    p.terms.clear();
    p.tags.clear();
    for (auto& w : *words) {
        std::string cur;
        for (char c : w + " ") {
            auto u = static_cast<unsigned char>(c);
            if (std::isalnum(u) || u >= 0x80) {
                cur += c;
            } else if (!cur.empty()) {
                if (!stop(cur)) p.terms.push_back(cur);
                cur.clear();
            }
        }
    }
    for (auto& t : *tags) {
        auto n = norm_tag(t);
        if (std::find(known_tags.begin(), known_tags.end(), n) != known_tags.end()) p.tags.push_back(n);
    }
    bool found = !p.terms.empty() || !p.tags.empty() || base.t0;
    auto& s = jget(*v, "summarize");
    p.summarize = base.summarize || (s.is_boolean() && s.get<bool>());
    p.confidence = found ? 0.9 : 0.0;
    return p;
}

}  // namespace ax
