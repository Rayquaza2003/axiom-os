// axion: the system AI service (see daemon.cpp). Configured by the same AXIOM_* variables as the CLI;
// `axiom daemon install` copies them into its LaunchAgent.
#include <iostream>
#include <thread>

#include "shell/shell.hpp"

int main() {
    using namespace ax;
    try {
        auto home = platform::home();
        auto backend = default_backend(home);
        auto dim = backend->dim();
        bool llm = backend->has_llm();
        auto http = daemon::start(home, backend, daemon::http_addr());
        std::cerr << std::format("axion: serving {} (embedding dim {}, LLM {}), API {}\n", (home / daemon::SOCK).string(), dim, llm ? "on" : "off",
                                 http ? "http://" + *http + "/v1" : "off");
        while (true) std::this_thread::sleep_for(std::chrono::hours(24));
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
