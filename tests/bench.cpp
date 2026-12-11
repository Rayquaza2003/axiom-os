// Bench gate: against a model server that serves one request at a time, axion keeps interactive requests fast
// under background load.
#include "check.hpp"

using namespace ax;

/// One slot and a FIFO queue, like llama-server with `-np 1`: 5 ms per text.
struct OneSlot : NpuBackend {
    Sender<std::pair<size_t, Sender<int>>> tx;
    explicit OneSlot(Sender<std::pair<size_t, Sender<int>>> t) : tx(std::move(t)) {}
    static std::shared_ptr<OneSlot> start() {
        auto [tx, rx] = channel<std::pair<size_t, Sender<int>>>();
        std::thread([rx = std::make_shared<Receiver<std::pair<size_t, Sender<int>>>>(std::move(rx))] {
            while (auto job = rx->recv()) {
                sleep_ms(static_cast<int>(5 * job->first));
                job->second.send(1);
            }
        }).detach();
        return std::make_shared<OneSlot>(std::move(tx));
    }
    size_t dim() const override { return 1; }
    Vecs embed(const std::vector<std::string>& texts) override {
        auto [done, wait] = channel<int>();
        tx.send({texts.size(), std::move(done)});
        wait.recv();
        return Vecs(texts.size(), Vec{1.0f});
    }
    bool has_llm() const override { return false; }
    std::string generate(const std::string&) override { throw Error("unreachable"); }
};

/// 64 texts per background request (320 ms on the server), one-text probes every 100 ms.
static const bench::Workload WORK = {
    "embed", 1, [](NpuBackend& b, size_t) { return b.embed_at(BACKGROUND, std::vector<std::string>(64, "passage")).size(); },
    [](NpuBackend& b) { b.embed_at(INTERACTIVE, {"query"}); }, std::chrono::milliseconds(100), "texts"};

int main() {
    TempDir tmp;
    auto phases = bench::run(tmp.path, OneSlot::start(), {&WORK}, 2.0, [](auto&) {}).at(0);
    auto p95 = [&](size_t i) { return daemon::percentile(phases[i].probes, 0.95); };
    CHECK(std::string(phases[0].label) == "no load" && std::string(phases[1].label) == "direct" && std::string(phases[2].label) == "through axion");
    CHECK(p95(0) < 0.05, std::format("an idle server answers a probe at once: {}", p95(0)));
    // direct: a probe waits out the 64-text batch ahead of it; through axion: at most one 16-text chunk
    CHECK(p95(1) > 2.0 * p95(2), std::format("direct p95 {:.3f}s vs axion p95 {:.3f}s", p95(1), p95(2)));
    CHECK(phases[1].units > 0 && phases[2].units > 0, "background work still progresses");
    CHECK(bench::render(WORK, phases).find("through axion vs direct: interactive p95") != std::string::npos);
    std::cout << "bench: ok\n";
}
