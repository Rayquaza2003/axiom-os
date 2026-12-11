// Runs only with a real model: `AXIOM_ENGINE_MODEL=ollama:qwen2.5:3b-instruct build/bin/test_engine_model`
// (and `AXIOM_ENGINE_EMBED` for the embedding check).
#include "check.hpp"
#ifdef AXIOM_ENGINE
#include "engine/engine.hpp"

using namespace ax;
using namespace ax::engine;

struct Slice {
    std::string text;
    double first;
    bool done;
};

/// One slice: its text, seconds to the first piece, and whether the answer finished.
static Slice slice(Engine& e, const std::string& prompt, const std::string& prefix, size_t n) {
    double t = platform::now();
    std::optional<double> first;
    std::string text;
    bool done = e.generate_stream(BACKGROUND, prompt, prefix, n, [&](const std::string& p) {
        if (!first) first = platform::now() - t;
        text += p;
        return true;
    });
    return {text, first.value_or(0), done};
}

static void paused_generations_resume_without_rereading_their_prompt(const std::string& spec) {
    auto e = Engine::load(resolve(spec), std::nullopt, {2, 2});
    std::string lng;
    for (int i = 0; i < 60; i++) lng += "The lighthouse keeper logged every passing ship. ";
    lng += "\nIn one sentence, what is this text about?";
    auto a = slice(*e, lng, "", 8);
    CHECK(!a.text.empty());
    // another generation runs while the first is paused
    CHECK(!e->generate("Name a colour.").empty());
    auto b = slice(*e, lng, a.text, 8);
    CHECK(!b.text.empty(), "the paused answer continues");
    CHECK(b.first < a.first / 2.0, std::format("resume took {:.3f}s, the first slice {:.3f}s: the prompt was read again", b.first, a.first));
    auto whole = a.text + b.text;
    while (true) {
        auto more = slice(*e, lng, whole, 8);
        whole += more.text;
        if (more.done) break;
    }
    CHECK(whole.size() > 20, whole);
    // idle past 2 s frees the model; the next request loads it again
    sleep_ms(3000);
    CHECK(!e->generate("Name a colour.").empty(), "the model reloads on demand");
}

static void generations_run_side_by_side_in_one_batch(const std::string& spec) {
    auto e = Engine::load(resolve(spec), std::nullopt, {60, 60});
    e->generate("Say hi.");  // load the model
    double t = platform::now();
    e->generate("Reply with one word: ready");
    double alone = platform::now() - t;
    std::vector<std::future<std::pair<std::string, double>>> bg;
    for (int i = 0; i < 3; i++)
        bg.push_back(std::async(std::launch::async, [e, i] {
            auto r = e->generate(std::format("Write a 150-word story about river number {}.", i));
            return std::pair(r, platform::now());
        }));
    sleep_ms(500);
    t = platform::now();
    e->generate("Reply with one word: ready");
    double busy = platform::now() - t, answered = platform::now();
    for (auto& f : bg) {
        auto [story, done] = f.get();
        CHECK(split_ws(story).size() > 50, story);
        CHECK(done > answered, "the quick answer came while the stories were still running");
    }
    CHECK(busy < alone * 4.0 + 0.5, std::format("with 3 answers running it took {:.2f}s, alone {:.2f}s: it waited instead of joining the batch", busy, alone));
}

static void long_prompts_use_the_whole_context(const std::string& spec) {
    auto e = Engine::load(resolve(spec), std::nullopt, {60, 60});
    // about 3000 tokens: past the old 2048 share per answer
    std::string notes;
    for (int i = 0; i < 190; i++) notes += "Note: the harbour office opens at nine and the ferry leaves at noon. ";
    std::string answer;
    auto failed = error_of([&] { answer = e->generate(notes + "\nWhen does the ferry leave? Answer in a few words."); });
    CHECK(failed.empty(), failed + " (" + e->describe() + ")");
    CHECK(lower(answer).find("noon") != std::string::npos || answer.find("12") != std::string::npos, answer);
    std::string too_long;
    for (int i = 0; i < 40'000; i++) too_long += "word ";
    auto err = error_of([&] { e->generate(too_long); });
    CHECK(err.find("tokens") != std::string::npos, err);
}

static void batched_embeddings_match_one_at_a_time(const std::string& spec) {
    auto e = Engine::load(std::nullopt, resolve(spec), {60, 60});
    std::vector<std::string> texts;
    for (int i = 0; i < 32; i++) texts.push_back(std::format("Passage {}: revenue, hiring and the roadmap for item {}.", i, i));
    e->embed(texts);  // load the model and size its buffers for a full batch
    double t = platform::now();
    Vecs one;
    for (auto& x : texts) one.push_back(e->embed({x}).at(0));
    double alone = platform::now() - t;
    t = platform::now();
    auto many = e->embed(texts);
    double batched = platform::now() - t;
    CHECK(many.size() == texts.size());
    for (size_t i = 0; i < one.size(); i++) {
        float cos = 0;
        for (size_t k = 0; k < one[i].size(); k++) cos += one[i][k] * many[i][k];
        CHECK(cos > 0.999f, std::format("batched and single embeddings differ: cosine {}", cos));
    }
    CHECK(batched < alone / 2.0, std::format("32 texts took {:.3f}s batched, {:.3f}s one by one", batched, alone));
}

int main() {
    if (const char* m = std::getenv("AXIOM_ENGINE_MODEL")) {
        paused_generations_resume_without_rereading_their_prompt(m);
        generations_run_side_by_side_in_one_batch(m);
        long_prompts_use_the_whole_context(m);
    } else {
        std::cout << "skipped chat tests: set AXIOM_ENGINE_MODEL to run\n";
    }
    if (const char* m = std::getenv("AXIOM_ENGINE_EMBED")) batched_embeddings_match_one_at_a_time(m);
    else std::cout << "skipped embedding test: set AXIOM_ENGINE_EMBED to run\n";
    std::cout << "engine_model: ok\n";
}
#else
int main() {
    std::cout << "engine_model: built without the engine\n";
}
#endif
