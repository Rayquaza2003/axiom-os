// NRM: sliced generations, preemption, prefill steps, cancellation.
#include "check.hpp"

using namespace ax;
using namespace ax::nrm;

/// Streams the answer word by word (a word is a token), 10 ms a word, resuming after any prefix it is given.
/// "count" answers "1 2 ... 60"; anything else answers "ready". Records (prompt, prefix) per call.
struct Words : NpuBackend {
    std::mutex m;
    std::vector<std::pair<std::string, std::string>> calls;
    size_t dim() const override { return 1; }
    Vecs embed(const std::vector<std::string>&) override { throw Error("unreachable"); }
    bool has_llm() const override { return true; }
    std::string generate(const std::string&) override { throw Error("the NRM streams"); }
    bool generate_stream(uint8_t, const std::string& prompt, const std::string& prefix, size_t max_tokens, const Piece& piece) override {
        {
            std::lock_guard l(m);
            calls.emplace_back(prompt, prefix);
        }
        std::vector<std::string> words;
        if (prompt == "count")
            for (int i = 1; i <= 60; i++) words.push_back(std::format("{} ", i));
        else
            words.push_back("ready");
        size_t at = 0, sent = 0;
        for (auto& w : words) {
            at += w.size();
            if (at <= prefix.size()) continue;
            if (sent == max_tokens) return false;
            sleep_ms(10);
            sent++;
            if (!piece(w)) return false;
        }
        return true;
    }
    /// The same answers as a chat; "tool" answers a 20-token tool call, which comes back empty when cut.
    json chat(uint8_t tier, const json& body) override {
        auto& msgs = body["messages"];
        auto& last = msgs.back();
        bool cont = last["role"] == "assistant";
        std::string prompt = cont ? msgs[msgs.size() - 2]["content"] : last["content"];
        std::string prefix = cont ? last["content"].get<std::string>() : "";
        size_t max = ju64(jget(body, "max_tokens")).value_or(SIZE_MAX);
        if (prompt == "tool") {
            {
                std::lock_guard l(m);
                calls.emplace_back(std::format("tool/{}", max), prefix);
            }
            if (max < 20) return {{"message", {{"role", "assistant"}, {"content", ""}}}, {"finish_reason", "length"}};
            return {{"message", {{"role", "assistant"}, {"content", ""}, {"tool_calls", {{{"id", "c"}}}}}}, {"finish_reason", "tool_calls"}};
        }
        std::string out;
        bool done = generate_stream(tier, prompt, prefix, max, [&](const std::string& p) {
            out += p;
            return true;
        });
        return {{"message", {{"role", "assistant"}, {"content", out}}}, {"finish_reason", done ? "stop" : "length"}};
    }
    std::vector<std::string> prompts() {
        std::lock_guard l(m);
        std::vector<std::string> v;
        for (auto& c : calls) v.push_back(c.first);
        return v;
    }
    std::vector<size_t> drain_lens() {
        std::lock_guard l(m);
        std::vector<size_t> v;
        for (auto& c : calls) v.push_back(c.first.size());
        calls.clear();
        return v;
    }
};

static json user(const std::string& text) {
    return {{"messages", {{{"role", "user"}, {"content", text}}}}};
}

static std::string full() {
    std::string s;
    for (int i = 1; i <= 60; i++) s += std::format("{} ", i);
    return s;
}

static void a_background_chat_yields_between_slices_and_a_cut_tool_call_reruns_whole() {
    auto words = std::make_shared<Words>();
    Nrm nrm(words, 0.05);
    auto bg = std::async(std::launch::async, [&] { return nrm.chat(BACKGROUND, user("count")); });
    // aging 0.05 s: the chat is 5 periods old when the interactive request comes
    sleep_ms(250);
    double t = platform::now();
    CHECK(nrm.generate(INTERACTIVE, "word") == "ready");
    CHECK(platform::now() - t < 0.1, std::format("interactive waited {:.3f}s behind a background chat", platform::now() - t));
    auto choice = bg.get();
    CHECK(choice["message"]["content"] == full() && choice["finish_reason"] == "stop", choice.dump());

    words->drain_lens();
    choice = nrm.chat(INTERACTIVE, user("tool"));
    CHECK(choice["message"]["tool_calls"][0]["id"] == "c");
    CHECK((words->prompts() == std::vector<std::string>{std::format("tool/{}", SLICE_TOKENS), std::format("tool/{}", SIZE_MAX)}),
          "the cut call reran without a limit");
}

static void prefill_steps_follow_the_measured_speed() {
    Prefill pf;
    pf.done(512, 8.0);  // 4x too slow: a quarter
    CHECK(pf.read == 512 && pf.step == 128);
    pf.done(640, 30.0);
    CHECK(pf.step == PREFILL_MIN);
    pf.done(768, 0.5);  // 4x too fast: only doubles
    CHECK(pf.step == 256);
    pf.done(1024, 1.0);
    CHECK(pf.step == 512);
}

static void a_long_background_prompt_is_read_in_steps() {
    auto words = std::make_shared<Words>();
    Nrm nrm(words, 30.0);
    std::string long_prompt = "a";
    for (int i = 0; i < 1500; i++) long_prompt += "é";  // 3001 bytes: a cut at an even byte falls inside a char
    nrm.generate(BACKGROUND, long_prompt);
    // instant steps: each one doubles
    CHECK((words->drain_lens() == std::vector<size_t>{511, 1535, 3001}));
    nrm.chat(BACKGROUND, user(long_prompt));
    CHECK((words->drain_lens() == std::vector<size_t>{511, 1535, 3001}));
    nrm.generate(INTERACTIVE, long_prompt);
    CHECK((words->drain_lens() == std::vector<size_t>{3001}), "only background jobs split their prompt");
}

static void interactive_generation_preempts_background_and_background_resumes() {
    // a 600 ms background answer; an interactive request 250 ms in
    auto words = std::make_shared<Words>();
    Nrm nrm(words, 30.0);
    auto bg = std::async(std::launch::async, [&] { return nrm.generate(BACKGROUND, "count"); });
    sleep_ms(250);
    double t = platform::now();
    CHECK(nrm.generate(INTERACTIVE, "word") == "ready");
    double waited = platform::now() - t;
    CHECK(bg.get() == full(), "the resumed answer is whole and in order");
    // a slice is 8 words (80 ms): the interactive answer waits at most for the slice in progress
    CHECK(waited < 0.1, std::format("interactive waited {:.3f}s behind a 600 ms background answer", waited));
    std::lock_guard l(words->m);
    auto& calls = words->calls;
    auto i = std::find_if(calls.begin(), calls.end(), [](auto& c) { return c.first == "word"; }) - calls.begin();
    CHECK((i > 0 && calls[0] == std::pair<std::string, std::string>("count", "")));
    for (size_t k = i + 1; k < calls.size(); k++) CHECK(calls[k].first == "count" && !calls[k].second.empty(), "the background resumed after its prefix");
    CHECK(calls.size() >= 60 / SLICE_TOKENS, "a long answer runs in slices");
}

static void a_resumed_background_answer_does_not_keep_its_age() {
    // aging 0.05 s: the answer is 5 periods old when the others come. A realtime job holds the worker so the
    // resumed answer and the interactive request are both queued when it ends; interactive goes next.
    auto words = std::make_shared<Words>();
    Nrm nrm(words, 0.05);
    auto bg = std::async(std::launch::async, [&] { return nrm.generate(BACKGROUND, "count"); });
    sleep_ms(250);
    auto rt = nrm.submit(REALTIME, [words] {
        sleep_ms(200);
        std::lock_guard l(words->m);
        words->calls.emplace_back("rt", "");
    });
    sleep_ms(20);
    CHECK(nrm.generate(INTERACTIVE, "word") == "ready");
    rt.get();
    (void)bg.get();
    auto calls = words->prompts();
    auto i = std::find(calls.begin(), calls.end(), "rt") - calls.begin();
    CHECK(calls.at(i + 1) == "word", join(calls, ","));
}

static void a_caller_that_goes_away_cancels_the_generation() {
    auto words = std::make_shared<Words>();
    Nrm nrm(words, 30.0);
    int seen = 0;
    double t = platform::now();
    auto err = error_of([&] { nrm.generate_with(INTERACTIVE, "count", [&](const std::string&) { return ++seen < 3; }); });
    CHECK(!err.empty() && seen == 3);
    CHECK(platform::now() - t < 0.15, "the 300 ms stream stopped early");
    CHECK(words->prompts().size() == 1, "no resume after a cancel");
}

int main() {
    a_background_chat_yields_between_slices_and_a_cut_tool_call_reruns_whole();
    prefill_steps_follow_the_measured_speed();
    a_long_background_prompt_is_read_in_steps();
    interactive_generation_preempts_background_and_background_resumes();
    a_resumed_background_answer_does_not_keep_its_age();
    a_caller_that_goes_away_cancels_the_generation();
    std::cout << "nrm: ok\n";
}
