// Minimal native app: searches and logs the top titles. Built with the project (`build/bin/hello`); point the
// manifest's `cmd` at the binary.
//
// ponytail: the wasm build is untested. It needs a wasm32 C++ toolchain (wasi-sdk) and must link no WASI
// imports, since the broker offers only `axiom.call` / `axiom.reply`:
//   clang++ --target=wasm32-wasi -O2 -nostartfiles -Wl,--no-entry -Wl,--export=memory -Isdk
//           -I<nlohmann include> -DAXIOM_WASM sdk/examples/hello.cpp -o hello.wasm
// and the manifest `"wasm": "hello.wasm"`.
#include "axiom_app.hpp"

static void hello() {
    try {
        for (auto& h : axiom::search("revenue")) axiom::log("hit: " + h.value("title", std::string("?")));
    } catch (const std::exception& e) {
        axiom::log(std::string("search refused: ") + e.what());
    }
}

#ifdef AXIOM_WASM
extern "C" __attribute__((export_name("run"))) void run() {
    hello();
}
#else
int main() {
    hello();
}
#endif
