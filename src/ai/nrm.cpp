// Neural Resource Manager: one worker, strict priority tiers with aging.
//
// Preemption is cooperative. `embed` queues one job per `EMBED_CHUNK` texts, so a higher-priority job waits
// for at most one chunk. `generate` streams in slices of `SLICE_TOKENS`: between slices, if a higher-tier job
// is waiting, the generation goes back in the queue and later resumes after the text it already produced. It
// ages from when it went back: had it kept the age of its request, a background answer older than `aging_s`
// would win the queue against every fresh interactive job, yield after one slice, and win again (measured: an
// interactive request waited 11.7 s behind a 110 s background chat). Slices end cleanly on the server, so
// nothing generated is thrown away (cancelling a stream instead costs Ollama 0.4-1.3 s). Backends that cannot
// stream (the `generate_stream` default) run to the end.
//
// Reading a long prompt (prefill) cannot be sliced by tokens, and at ~90 tokens/s a 10k-token agent prompt
// would hold the worker for ~110 s. So a BACKGROUND job reads its prompt in steps of about `PREFILL_S`: each
// step sends the prompt cut there and asks for one token, which leaves the read part in the server's prefix
// cache (Ollama keeps it across other requests), and checks for higher-tier work between steps. Steps are
// sized by time, not characters: digit-heavy text runs ~2 chars a token against ~4 for prose, and prefill
// slows as the context grows (measured on an M1 with 8 GB: 90 tokens/s near empty, 50 at 2k tokens).
//
// ponytail: a resumed generation re-sends its prompt and partial answer, and the server re-reads them when
// other work used its cache meanwhile; an engine that keeps paused sequences in memory avoids that.
//
// With axion running, the NRM that matters is the daemon's: a client process's backend forwards each job's
// tier there, so all processes on the machine share one queue.
#include "ai.hpp"

namespace ax {

using namespace nrm;

/// Finished jobs kept for `recent`.
constexpr size_t LOG = 1024;

static void push_log(Nrm::Log& log, JobLog job) {
    std::lock_guard l(log.m);
    if (log.done.size() == LOG) log.done.pop_front();
    log.done.push_back(job);
}

/// Lower runs first: the tier, minus one per `aging_s` waited.
static double rank(uint8_t tier, double enqueued, double now, double aging_s) {
    return tier - (now - enqueued) / aging_s;
}

/// Whether a job of a strictly higher tier is waiting. Aging only orders the queue: an old background
/// generation still yields to a fresh interactive one, and a whole slice runs every time it is picked.
static bool outranked(Nrm::Queue& q, uint8_t tier) {
    std::lock_guard l(q.m);
    return std::any_of(q.jobs.begin(), q.jobs.end(), [&](const Nrm::Job& j) { return j.tier < tier; });
}

/// Characters of text in a chat's messages.
static size_t chat_chars(const json& body) {
    size_t n = 0;
    if (auto& m = jget(body, "messages"); m.is_array())
        for (auto& msg : m)
            if (auto& c = jget(msg, "content"); c.is_string()) n += c.get_ref<const std::string&>().size();
    return n;
}

/// `body` with its messages cut after `n` chars of text, asking for one token: a prefill step.
static json chat_cut(const json& body, size_t n) {
    json b = body, kept = json::array();
    if (auto& msgs = jget(body, "messages"); msgs.is_array()) {
        for (auto m : msgs) {
            if (auto& c = jget(m, "content"); c.is_string()) {
                auto& s = c.get_ref<const std::string&>();
                if (s.size() >= n) {
                    m["content"] = s.substr(0, floor_boundary(s, n));
                    kept.push_back(m);
                    break;
                }
                n -= s.size();
            }
            kept.push_back(m);
        }
    }
    b["messages"] = kept;
    b["max_tokens"] = 1;
    return b;
}

/// Where a sliced chat stands between jobs.
struct ChatState {
    Prefill prefill;
    /// Answer text so far.
    std::string prefix;
    /// Tokens generated so far, against the client's `max_tokens`.
    size_t used = 0;
};

/// Runs a chat's steps until it ends (the choice) or a higher tier waits (nullopt).
static std::optional<json> chat_steps(NpuBackend& b, Nrm::Queue& q, uint8_t tier, const json& body, ChatState& st) {
    size_t limit = ju64(jget(body, "max_tokens")).value_or(SIZE_MAX);
    while (true) {
        auto cut = st.prefix.empty() ? st.prefill.next_cut(tier, chat_chars(body)) : std::nullopt;
        if (cut) {
            double t = platform::now();
            b.chat(tier, chat_cut(body, *cut));
            st.prefill.done(*cut, platform::now() - t);
        } else {
            size_t left = limit - st.used;
            json req = body;
            if (!st.prefix.empty()) {
                if (!jget(req, "messages").is_array()) fail("messages must be a list");
                req["messages"].push_back({{"role", "assistant"}, {"content", st.prefix}});
            }
            size_t slice = std::min(SLICE_TOKENS, left);
            req["max_tokens"] = slice;
            json choice = b.chat(tier, req);
            auto piece = jstr_or(J(choice, "message", "content"), "");
            bool cut_off = jget(choice, "finish_reason") == "length" && slice < left;
            if (cut_off && piece.empty() && J(choice, "message", "tool_calls").is_null()) {
                // the slice ended inside a tool call, which the server drops when cut: run this one to its end
                if (body.contains("max_tokens")) req["max_tokens"] = left;
                else req.erase("max_tokens");
                choice = b.chat(tier, req);
            } else if (cut_off) {
                st.prefix += piece;
                st.used += slice;
                if (outranked(q, tier)) return std::nullopt;
                continue;
            }
            auto rest = jstr_or(J(choice, "message", "content"), "");
            choice["message"]["content"] = st.prefix + rest;
            return choice;
        }
        if (outranked(q, tier)) return std::nullopt;
    }
}

Nrm::Nrm(std::shared_ptr<NpuBackend> b, double aging_s)
    : backend(std::move(b)), q_(std::make_shared<Queue>()), log_(std::make_shared<Log>()) {
    std::thread([q = q_, log = log_, aging_s] {
        while (true) {
            Job job;
            double t;
            {
                std::unique_lock l(q->m);
                q->cv.wait(l, [&] { return !q->jobs.empty(); });
                t = platform::now();
                size_t best = 0;
                for (size_t i = 1; i < q->jobs.size(); i++)
                    if (rank(q->jobs[i].tier, q->jobs[i].enqueued, t, aging_s) < rank(q->jobs[best].tier, q->jobs[best].enqueued, t, aging_s))
                        best = i;
                job = std::move(q->jobs[best]);
                q->jobs.erase(q->jobs.begin() + static_cast<ptrdiff_t>(best));
            }
            try {
                job.run();
            } catch (...) {
            }
            job.run = nullptr;  // release what the job holds (such as a sender) before logging
            push_log(*log, {job.tier, t - job.enqueued, platform::now() - t});
        }
    }).detach();
}

void Nrm::push(uint8_t tier, std::function<void()> run) {
    {
        std::lock_guard l(q_->m);
        q_->jobs.push_back({tier, platform::now(), std::move(run)});
    }
    q_->cv.notify_one();
}

std::vector<JobLog> Nrm::recent() {
    std::lock_guard l(log_->m);
    return {log_->done.begin(), log_->done.end()};
}

std::array<size_t, 3> Nrm::queued() {
    std::array<size_t, 3> n{};
    std::lock_guard l(q_->m);
    for (auto& j : q_->jobs) n[std::min<size_t>(j.tier, 2)]++;
    return n;
}

Vecs Nrm::embed(uint8_t tier, std::vector<std::string> texts) {
    std::vector<std::future<Vecs>> jobs;
    for (size_t i = 0; i < texts.size(); i += EMBED_CHUNK) {
        std::vector<std::string> c(texts.begin() + i, texts.begin() + std::min(texts.size(), i + EMBED_CHUNK));
        jobs.push_back(submit(tier, [b = backend, c = std::move(c), tier] { return b->embed_at(tier, c); }));
    }
    Vecs out;
    for (auto& j : jobs) {
        auto v = j.get();
        out.insert(out.end(), v.begin(), v.end());
    }
    return out;
}

std::string Nrm::generate(uint8_t tier, const std::string& prompt) {
    return generate_with(tier, prompt, [](const std::string&) { return true; });
}

std::string Nrm::generate_with(uint8_t tier, const std::string& prompt, const Piece& on_piece) {
    double since = platform::now();
    std::string out;
    if (backend->batches()) {
        // it runs this alongside other generations and orders them by tier itself
        bool cancelled = false, done = false;
        std::exception_ptr err;
        try {
            done = backend->generate_stream(tier, prompt, "", SIZE_MAX, [&](const std::string& piece) {
                out += piece;
                cancelled = !on_piece(piece);
                return !cancelled;
            });
        } catch (...) {
            err = std::current_exception();
        }
        push_log(*log_, {tier, 0.0, platform::now() - since});
        if (cancelled) fail("generation cancelled");
        if (err) std::rethrow_exception(err);
        if (!done) fail("the answer stopped early");
        return out;
    }
    Prefill pf;
    while (true) {
        auto [tx, rx] = channel<std::string>();
        auto job = submit(tier, [b = backend, p = prompt, prefix = out, q = q_, tx = std::move(tx), pf, tier]() mutable {
            Defer close{[&] { tx.close(); }};
            while (prefix.empty()) {
                auto cut = pf.next_cut(tier, p.size());
                if (!cut) break;
                size_t c = floor_boundary(p, *cut);
                double t = platform::now();
                b->generate_stream(tier, p.substr(0, c), "", 1, [](const std::string&) { return true; });
                pf.done(c, platform::now() - t);
                if (outranked(*q, tier)) return std::pair(false, pf);
            }
            while (true) {
                std::string got;
                bool gone = false;
                bool done = b->generate_stream(tier, p, prefix, SLICE_TOKENS, [&](const std::string& piece) {
                    got += piece;
                    gone = !tx.send(piece);
                    return !gone;
                });
                if (done || gone || outranked(*q, tier)) return std::pair(done, pf);
                if (got.empty()) fail("the model stopped making progress");
                prefix += got;
            }
        });
        bool cancelled = false;
        while (auto piece = rx.recv()) {
            out += *piece;
            if (!on_piece(*piece)) {
                cancelled = true;
                rx.close();  // the stream stops at its next piece
                break;
            }
        }
        auto [finished, next] = job.get();
        pf = next;
        if (cancelled) fail("generation cancelled");
        if (finished) return out;
    }
}

json Nrm::chat(uint8_t tier, const json& body) {
    auto st = std::make_shared<ChatState>();
    while (true) {
        auto job = submit(tier, [b = backend, q = q_, body, st, tier] { return chat_steps(*b, *q, tier, body, *st); });
        if (auto r = job.get()) return *r;
    }
}

}  // namespace ax
