#include <aloe/fabric>
#include <aloe/scenario>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Runs one scenario script over the TCP brick on the fabric and prints, as JSON, each connection's state after every
// script line, for the design page under docs/design:
//
//     scenario_capture <script.pkt> [--congestion newreno|none] [--neighbours static|learned]
//
// NewReno when the script allows it, over the static brick, with no checksum offloads. Exit 0 with the JSON on
// standard output; 1 with the parse error or the runner's failure on standard error and nothing on standard output;
// 2 on a bad argument.

namespace {

    constexpr int exit_failed = 1;
    constexpr int exit_usage  = 2;

    /// Runs `script` over the harness type and prints the capture, or the failure.
    template <typename HarnessT, typename RunnerT, typename CaptureT>
    int capture(const aloe::scenario::Script& script,
                const std::string& path,
                const std::string_view congestion,
                const std::string_view neighbours) {
        try {
            HarnessT harness{aloe::scenario::configured(aloe::scenario::HarnessConfig{}, script)};
            CaptureT recorder{harness};
            RunnerT runner{harness, script};
            runner.observe(std::ref(recorder));
            if (const auto result = runner.run(); !result) {
                std::cerr << aloe::scenario::format(result.error(), path) << '\n';
                return exit_failed;
            }
            std::cout << aloe::scenario::to_json(path, congestion, neighbours, recorder.lines()) << '\n';
            return EXIT_SUCCESS;
        } catch (const std::exception& error) {
            // A configuration the stack refuses, or a frame the harness cannot build: a failure like any other.
            std::cerr << path << ": " << error.what() << '\n';
            return exit_failed;
        }
    }

    int usage() {
        std::cerr << "usage: scenario_capture <script.pkt> [--congestion newreno|none] [--neighbours static|learned]\n";
        return exit_usage;
    }

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string_view> arguments(argv + 1, argv + argc);
    std::optional<std::string> path;
    std::optional<std::string_view> congestion;
    std::string_view neighbours = "static";
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string_view argument = arguments[index];
        if ((argument == "--congestion" || argument == "--neighbours") && index + 1 < arguments.size()) {
            const std::string_view value = arguments[++index];
            if (argument == "--congestion" && (value == "newreno" || value == "none")) {
                congestion = value;
            } else if (argument == "--neighbours" && (value == "static" || value == "learned")) {
                neighbours = value;
            } else {
                return usage();
            }
        } else if (!argument.starts_with("--") && !path) {
            path = std::string{argument};
        } else {
            return usage();
        }
    }
    if (!path) {
        return usage();
    }

    std::ifstream file{*path};
    if (!file.is_open()) {
        std::cerr << "cannot open " << *path << '\n';
        return exit_failed;
    }
    const std::string text{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    const auto script = aloe::scenario::parse_script(text);
    if (!script) {
        std::cerr << *path << ':' << script.error().line << ':' << script.error().column << ": "
                  << script.error().message << '\n';
        return exit_failed;
    }
    if (!congestion) {
        congestion = script->congestion == aloe::scenario::CongestionChoice::None ? "none" : "newreno";
    }

    using namespace aloe::scenario;
    const bool newreno = *congestion == "newreno";
    if (neighbours == "static") {
        return newreno ? capture<StaticHarness, StaticRunner, StaticCapture>(*script, *path, *congestion, neighbours)
                       : capture<StaticNoCongestionHarness, StaticNoCongestionRunner, StaticNoCongestionCapture>(
                             *script, *path, *congestion, neighbours);
    }
    return newreno ? capture<Harness, Runner, Capture>(*script, *path, *congestion, neighbours)
                   : capture<NoCongestionHarness, NoCongestionRunner, NoCongestionCapture>(
                         *script, *path, *congestion, neighbours);
}
