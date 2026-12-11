// Unit checks: ioreg and vm_stat parsing, the LLM plan merge, engine load planning, model detection, the app
// SDK, BLAKE2s vectors.
#include "../sdk/axiom_app.hpp"
#include "check.hpp"
#include "mesh/mesh.hpp"
#ifdef AXIOM_ENGINE
#include "engine/engine.hpp"
#endif

using namespace ax;

static void gpu_time_sums_per_process() {
    auto ioreg = R"(+-o AGXAcceleratorG13G_B0  <class AGXAcceleratorG13G_B0>
  +-o AGXDeviceUserClient  <class AGXDeviceUserClient>
  |     "AppUsage" = ({"API"="Metal","lastSubmittedTime"=5,"accumulatedGPUTime"=100},{"API"="Metal","accumulatedGPUTime"=20})
  |     "IOUserClientCreator" = "pid 439, WindowServer"
  +-o AGXDeviceUserClient  <class AGXDeviceUserClient>
  |     "AppUsage" = ({"API"="Metal","accumulatedGPUTime"=3})
  |     "IOUserClientCreator" = "pid 439, WindowServer"
  +-o AGXDeviceUserClient  <class AGXDeviceUserClient>
  |     "AppUsage" = ()
  |     "IOUserClientCreator" = "pid 77, llama-server"
)";
    auto g = platform::parse_gpu_ns(ioreg);
    CHECK((g[439] == std::pair<uint64_t, std::string>(123, "WindowServer")));
    CHECK((g[77] == std::pair<uint64_t, std::string>(0, "llama-server")));
    CHECK(g.size() == 2, "the accelerator itself has no creator pid");
}

static void vm_stat_counts_reclaimable_pages() {
    auto out = "Mach Virtual Memory Statistics: (page size of 16384 bytes)\nPages free:      10.\nPages active:   999.\n"
               "Pages inactive:  20.\nPages speculative: 3.\nPages wired down: 7.\nPages purgeable: 1.\n";
    CHECK(platform::parse_vm_stat(out) == 34 * 16384);
}

static void refine_takes_llm_terms_and_known_tags_only() {
    std::vector<std::string> known{"finance", "travel"};
    auto base = plan("money stuff from q3", known, 1.79e9);
    CHECK(base.tags.empty() && base.t0);
    auto p = refine(base, "Sure:\n{\"terms\": [\"Revenue\", \"the budget\"], \"tags\": [\"Finance\", \"made-up\"], \"summarize\": true}", known);
    CHECK((p.terms == std::vector<std::string>{"revenue", "budget"} && p.tags == std::vector<std::string>{"finance"}));
    CHECK(p.summarize && p.confidence >= 0.7 && p.t0 == base.t0, "dates come from the rules");
    auto kept = refine(base, "I cannot help with that", known);
    CHECK(kept.terms == base.terms && kept.confidence == base.confidence);
}

#ifdef AXIOM_ENGINE
static void plans_fit_the_model_to_the_machine() {
    using namespace ax::engine;
    constexpr uint64_t GB = 1ull << 30;
    // a 3B model: 1.8 GB of weights, 36 layers, 36 KB of KV cache per token
    Need need{1'800'000'000, 36, 36'864};
    auto roomy = plan(need, {5 * GB, 6 * GB, 1}, 8192);
    CHECK(roomy.gpu_layers == 36 && roomy.ctx == 8192, roomy.note);
    // 2.5 GB free: the 300 MB context still fits next to the weights
    auto tight = plan(need, {5 * GB, 5 * GB / 2, 1}, 8192);
    CHECK(tight.gpu_layers == 36, tight.note);
    // 2.2 GB free: some layers stay on the CPU, the context stays whole
    auto tighter = plan(need, {5 * GB, 2'200'000'000, 1}, 8192);
    CHECK(tighter.ctx == 8192 && tighter.gpu_layers < 36 && tighter.gpu_layers > 0, tighter.note);
    CHECK(tighter.note.find("of 36 layers on the GPU") != std::string::npos, tighter.note);
    // 1.2 GB free: the KV cache would crowd memory, so the context shrinks too
    auto small = plan(need, {5 * GB, 1'200'000'000, 1}, 8192);
    CHECK(small.ctx < 8192 && small.note.find("shrunk") != std::string::npos, small.note);
    // under memory pressure only half the available memory counts
    auto pressed = plan(need, {5 * GB, 3 * GB, 2}, 8192);
    CHECK(pressed.gpu_layers < 36, pressed.note);
    auto none = plan(need, {0, GB, 1}, 8192);
    CHECK(none.gpu_layers == 0 && none.ctx == 2048);
    CHECK(none.note.find("run on the CPU") != std::string::npos, none.note);
}

static void ollama_names_resolve_to_their_model_blob() {
    TempDir tmp;
    write(tmp / "manifests/registry.ollama.ai/library/qwen2.5/3b",
          R"({"layers":[{"mediaType":"application/vnd.ollama.image.template","digest":"sha256:aa"},
            {"mediaType":"application/vnd.ollama.image.model","digest":"sha256:bb"}]})");
    CHECK(engine::resolve_in(tmp.path, "ollama:qwen2.5:3b") == tmp / "blobs/sha256-bb");
    CHECK(!error_of([&] { engine::resolve_in(tmp.path, "ollama:qwen2.5"); }).empty(), "the default tag is latest, which is missing");
    CHECK(engine::resolve_in(tmp.path, "/m/x.gguf") == fs::path("/m/x.gguf"));
}
#endif

/// A GGUF v3 header: one u32 entry, one string array, then `general.name`.
static std::string gguf(const std::string& name) {
    std::string h = "GGUF";
    auto u = [&](uint64_t v, int n) {
        for (int i = 0; i < n; i++) h += static_cast<char>(v >> (8 * i));
    };
    auto s = [&](const std::string& x) {
        u(x.size(), 8);
        h += x;
    };
    u(3, 4), u(0, 8), u(3, 8);
    s("general.alignment"), u(4, 4), u(32, 4);
    s("general.tags"), u(9, 4), u(8, 4), u(2, 8), s("chat"), s("code");
    s("general.name"), u(8, 4), s(name);
    return h;
}

static void finds_models_by_name_and_content() {
    auto h = gguf("Qwen2.5 3B Instruct");
    CHECK(monitor::gguf_name(h) == "Qwen2.5 3B Instruct");
    CHECK(!monitor::gguf_name(h.substr(0, h.size() - 3)), "a cut header is not a name");
    TempDir tmp;
    auto make = [&](const char* rel, const std::string& head, size_t len) {
        auto p = tmp / rel;
        std::string b = head;
        b.resize(std::max(len, head.size()), '\0');
        write(p, b);
        return p;
    };
    size_t mb = 2 << 20;
    // Ollama blobs have no extension: GGUF by content, named from the header
    CHECK(monitor::model_file(make("blobs/sha256-5ee4", h, mb))->second == "Qwen2.5 3B Instruct (GGUF 2 MB)");
    std::string st(8, '\0');
    st[0] = 40;
    st += '{';
    CHECK(monitor::model_file(make("hub/models--Qwen--Qwen2.5-3B/blobs/9f1c", st, mb))->second == "Qwen/Qwen2.5-3B (safetensors 2 MB)");
    CHECK(monitor::model_file(make("Spotlight.bundle/spotlight_l2.mlmodelc/_B0000.DAT", "", 10))->second == "spotlight_l2 (Core ML)");
    CHECK(monitor::model_file(make("x.onnx", "", 10))->second == "x.onnx (ONNX 0 KB)");
    CHECK(!monitor::model_file(make("tiny", h, 4096)), "magic in a small file is not weights");
    CHECK(!monitor::model_file(make("libfoo", "\xcf\xfa\xed\xfe", mb)), "a large binary is not a model");
    CHECK(!monitor::model_file(tmp.path), "directories are not files");
}

static void sdk_replies_map_to_results() {
    CHECK(axiom::parse_reply(R"({"id":1,"ok":[1,2]})") == json::array({1, 2}));
    try {
        axiom::parse_reply(R"({"id":1,"error":"capability denied: search"})");
        CHECK(false);
    } catch (const axiom::Denied& e) {
        CHECK(std::string(e.what()) == "capability denied: search");
    }
    CHECK(!error_of([] { axiom::parse_reply("garbage"); }).empty());
}

static void blake2s_test_vectors() {
    auto h = [](std::string_view s) {
        auto d = mesh::blake2s(s);
        return hex(d.data(), d.size());
    };
    CHECK(h("") == "69217a3079908094e11121d042354a7c1f55b6482ca1a51e1b250dfd1ed0eef9");
    CHECK(h("abc") == "508c5e8c327c14e2e1a72ba34eeb452f37458b209ed63a294d999b4c86675982");
}

int main() {
    gpu_time_sums_per_process();
    vm_stat_counts_reclaimable_pages();
    refine_takes_llm_terms_and_known_tags_only();
#ifdef AXIOM_ENGINE
    plans_fit_the_model_to_the_machine();
    ollama_names_resolve_to_their_model_blob();
#endif
    finds_models_by_name_and_content();
    sdk_replies_map_to_results();
    blake2s_test_vectors();
    std::cout << "units: ok\n";
}
