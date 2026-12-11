// `axiom bench`: does the shared AI service help? Each workload runs three ways: with no load; with background
// load sent straight to the model server, the way every app calls it today; and with the same load through
// axion at background priority. Reported: latency of a small interactive request (p50, p95, max), background
// throughput, and the GPU busy share and AI memory from the activity monitor.
#include <atomic>
#include <thread>

#include "shell.hpp"

namespace ax::bench {

using daemon::fmt_secs;
using daemon::percentile;

const Workload EMBED = {
    "embed", 1,
    [](NpuBackend& b, size_t n) {
        std::vector<std::string> texts;
        for (int i = 0; i < 128; i++) {
            auto p = std::format("Passage {}-{}: the quarterly report covers revenue, hiring, pricing and the roadmap. ", n, i);
            texts.push_back(p + p + p);
        }
        return b.embed_at(BACKGROUND, texts).size();
    },
    [](NpuBackend& b) { b.embed_at(INTERACTIVE, {"what did we decide about pricing"}); },
    std::chrono::milliseconds(500), "texts"};

const Workload GENERATE = {
    "generate", 3,
    [](NpuBackend& b, size_t n) {
        b.generate_at(BACKGROUND, std::format("Write three sentences about river number {}.", n));
        return size_t(1);
    },
    [](NpuBackend& b) { b.generate_at(INTERACTIVE, "Reply with one word: ready"); },
    std::chrono::seconds(1), "replies"};

static Phase phase(const char* label, std::shared_ptr<NpuBackend> b, const Workload& w, bool loaded, double secs) {
    auto before = monitor::sample();
    std::atomic<bool> stop{false};
    double end = platform::now() + secs;
    std::vector<std::future<size_t>> loaders;
    for (size_t c = 0; c < (loaded ? w.clients : 0); c++)
        loaders.push_back(std::async(std::launch::async, [&, b, c] {
            size_t units = 0;
            for (size_t n = (c + 1) * 1'000'000; !stop; n++) {
                size_t u = w.load(*b, n);
                if (platform::now() <= end) units += u;
            }
            return units;
        }));
    std::vector<double> probes;
    std::exception_ptr err;
    try {
        while (platform::now() < end) {
            std::this_thread::sleep_for(w.probe_every);  // also lets the load fill the queue before the first probe
            double t = platform::now();
            w.probe(*b);
            probes.push_back(platform::now() - t);
        }
    } catch (...) {
        err = std::current_exception();
    }
    stop = true;
    size_t units = 0;
    for (auto& l : loaders) units += l.get();
    if (err) std::rethrow_exception(err);
    auto r = monitor::report(before, monitor::sample(), false);
    uint64_t mem = 0;
    for (auto& x : r.rows) mem += x.memory;
    return {label, loaded, probes, units, secs, r.gpu_all, mem};
}

std::vector<std::vector<Phase>> run(const Path& home, std::shared_ptr<NpuBackend> backend, const std::vector<const Workload*>& workloads,
                                    double secs, const std::function<void(const std::string&)>& progress) {
    auto dir = home / "bench";
    platform::makedirs(dir);
    daemon::start(dir, backend, std::nullopt);
    std::shared_ptr<NpuBackend> via = daemon::connect(dir);
    if (!via) fail("bench daemon unreachable");
    std::vector<std::vector<Phase>> out;
    for (auto* w : workloads) {
        progress(std::format("{}: warming up", w->name));
        w->probe(*backend);
        w->load(*backend, 0);
        std::vector<Phase> phases;
        const std::tuple<const char*, std::shared_ptr<NpuBackend>, bool, double> runs[] = {
            {"no load", backend, false, std::min(secs, 5.0)}, {"direct", backend, true, secs}, {"through axion", via, true, secs}};
        for (auto& [label, b, loaded, s] : runs) {
            progress(std::format("{}: {}, {:.0f}s", w->name, label, s));
            phases.push_back(phase(label, b, *w, loaded, s));
        }
        out.push_back(std::move(phases));
    }
    return out;
}

std::string render(const Workload& w, const std::vector<Phase>& phases) {
    auto p95 = [](const Phase& p) { return percentile(p.probes, 0.95); };
    auto rate = [](const Phase& p) { return static_cast<double>(p.units) / p.secs; };
    auto out = std::format("{}: {} background client(s), one interactive request every {}\n", w.name, w.clients,
                           fmt_secs(std::chrono::duration<double>(w.probe_every).count()));
    out += std::format("  {:<15} {:>6} {:>9} {:>9} {:>9} {:>18} {:>9} {:>10}\n", "", "probes", "p50", "p95", "max", "background", "GPU busy", "AI memory");
    for (auto& p : phases) {
        auto bg = p.loaded ? std::format("{:.2f} {}/s", rate(p), w.unit) : std::string("-");
        out += std::format("  {:<15} {:>6} {:>9} {:>9} {:>9} {:>18} {:>8.0f}% {:>10}\n", p.label, p.probes.size(), fmt_secs(percentile(p.probes, 0.5)),
                           fmt_secs(percentile(p.probes, 0.95)), fmt_secs(percentile(p.probes, 1.0)), bg, p.gpu, monitor::size(p.ai_memory));
    }
    if (phases.size() == 3) {
        auto& direct = phases[1];
        auto& via = phases[2];
        double r = p95(direct) / std::max(p95(via), 1e-6), t = rate(via) / std::max(rate(direct), 1e-9) - 1.0;
        auto speed = r >= 1.0 ? std::format("{:.1f}x lower", r) : std::format("{:.1f}x higher", 1.0 / r);
        out += std::format("  through axion vs direct: interactive p95 {}, background throughput {:+.0f}%\n", speed, t * 100.0);
    }
    return out;
}

}  // namespace ax::bench
