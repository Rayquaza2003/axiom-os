// AI monitor gate: a process holding a model shows up with its counters.
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

#include "check.hpp"

extern char** environ;

using namespace ax;

int main() {
    // an extensionless GGUF file, like an Ollama blob, named on a command line like `llama-server --model`
    TempDir tmp;
    auto blob = tmp / "sha256-test";
    std::string h = "GGUF";
    auto u = [&](uint64_t v, int n) {
        for (int i = 0; i < n; i++) h += static_cast<char>(v >> (8 * i));
    };
    u(3, 4), u(0, 8), u(1, 8);
    u(12, 8), h += "general.name", u(8, 4);
    u(10, 8), h += "Test Model";
    h.resize(2 << 20, '\0');
    write(blob, h);
    int in[2];
    CHECK(pipe(in) == 0);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_addclose(&fa, in[1]);
    std::string b = blob.string();
    char* argv[] = {const_cast<char*>("sh"), const_cast<char*>("-c"), const_cast<char*>("read x"), b.data(), nullptr};
    pid_t pid;
    CHECK(posix_spawnp(&pid, "sh", &fa, nullptr, argv, environ) == 0);
    close(in[0]);

    auto a = monitor::sample();
    sleep_ms(200);
    auto s = monitor::sample();
    auto r = monitor::report(a, s, false);
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);

    auto row = std::find_if(r.rows.begin(), r.rows.end(), [&](auto& x) { return x.pid == pid; });
    CHECK(row != r.rows.end(), "the model holder is listed");
    CHECK(row->model == "Test Model (GGUF 2 MB)", row->model.value_or("none"));
    CHECK(!row->name.empty() && row->memory > 0, "counters come from proc_pid_rusage");
    CHECK(r.window_s >= 0.2 && monitor::render(r).find("Test Model (GGUF 2 MB)") != std::string::npos);
    std::cout << "monitor: ok\n";
}
