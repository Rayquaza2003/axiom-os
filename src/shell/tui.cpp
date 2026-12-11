// Minimal terminal UI: one prompt, one answer pane. Esc quits, Ctrl-S speaks the answer.
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>

#include "shell.hpp"

namespace ax::tui {

using namespace ftxui;

static std::string header(const QueryResult& r) {
    std::vector<std::string> tags;
    for (auto& t : r.plan.tags) tags.push_back(q(t));
    return std::format("[{}, confidence {:.2f}, tags [{}]]", mode_name(r.mode), r.plan.confidence, join(tags, ", "));
}

void run(Axiom& ax) {
    std::string input, out = "Ask anything about your files. Enter runs, Ctrl-S speaks the answer, Esc quits.";
    auto screen = ScreenInteractive::Fullscreen();
    auto view = Renderer([&] {
        Elements lines;
        for (auto l : split(out, "\n")) lines.push_back(paragraph(std::string(l)));
        return vbox({window(text("axiom"), text(input)), window(text("answer"), vbox(std::move(lines))) | flex});
    });
    auto app = CatchEvent(view, [&](Event e) {
        if (e == Event::Escape) {
            screen.Exit();
        } else if (e == Event::Special("\x13")) {  // Ctrl-S
            try {
                ax.speak(out);
            } catch (const std::exception& x) {
                out = std::string("error: ") + x.what();
            }
        } else if (e == Event::Return) {
            try {
                auto [r, t] = ax.ask(input, platform::now(), std::nullopt, false);
                out = header(r) + "\n" + t;
            } catch (const std::exception& x) {
                out = std::string("error: ") + x.what();
            }
        } else if (e == Event::Backspace) {
            while (!input.empty() && (static_cast<unsigned char>(input.back()) & 0xc0) == 0x80) input.pop_back();
            if (!input.empty()) input.pop_back();
        } else if (e.is_character()) {
            input += e.character();
        } else {
            return false;
        }
        return true;
    });
    screen.Loop(app);
}

}  // namespace ax::tui
