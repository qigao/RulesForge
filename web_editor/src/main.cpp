#include "rulesforge/http_server.hpp"

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>

namespace {

void print_usage(char const* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [--host <ip>] [--port <0..65535>] [--web-root <dir>] [--workers <n>]\n"
                 "       [--program <bundle.json> --rhs-wasm <rules.wasm>]\n",
                 argv0 ? argv0 : "rulesforge_web_editor");
}

bool parse_u16(std::string_view text, uint16_t& out) {
    unsigned int value = 0u;
    auto const [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value > 65535u) {
        return false;
    }
    out = static_cast<uint16_t>(value);
    return true;
}

bool parse_size(std::string_view text, std::size_t& out) {
    std::size_t value = 0u;
    auto const [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0u) {
        return false;
    }
    out = value;
    return true;
}

} // namespace

int main(int argc, char** argv) {
    rulesforge::web_editor::HttpServerConfig config;

    for (int i = 1; i < argc; ++i) {
        std::string_view const arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        }
        if (arg == "--host" && i + 1 < argc) {
            config.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            if (!parse_u16(argv[++i], config.port)) {
                std::fprintf(stderr, "Invalid --port value.\n");
                return EXIT_FAILURE;
            }
        } else if (arg == "--web-root" && i + 1 < argc) {
            config.web_root = argv[++i];
        } else if (arg == "--program" && i + 1 < argc) {
            config.program_bundle = argv[++i];
        } else if (arg == "--rhs-wasm" && i + 1 < argc) {
            config.rhs_wasm = argv[++i];
        } else if (arg == "--workers" && i + 1 < argc) {
            if (!parse_size(argv[++i], config.worker_threads)) {
                std::fprintf(stderr, "Invalid --workers value.\n");
                return EXIT_FAILURE;
            }
        } else {
            std::fprintf(stderr, "Unknown or incomplete argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    try {
        rulesforge::web_editor::RulesForgeHttpServer server;
        server.start(config);

        std::printf("RulesForge HTTP Studio & API running at http://%s:%u/\n",
                    config.host.c_str(),
                    static_cast<unsigned int>(server.port()));
        std::printf("  GET  /                       Web Editor (full docs/dsl.md)\n");
        std::printf("  GET  /api/v1/health          Service health\n");
        std::printf("  POST /api/v1/rfl/validate    Validate RFL + virtual imports & .schema\n");
        std::printf("  POST /api/v1/decision-table/validate  Validate Decision Table CSV\n");
        std::printf("  POST /api/v1/rfl/tokenize    Canonical RFL lexer tokens\n");
        std::printf("  POST /api/v1/rules/try       Run an editor draft with Wasm RHS\n");
        if (!config.program_bundle.empty()) {
            std::printf("  POST /api/v1/rules/execute  Execute the configured Program with Wasm RHS\n");
        }
        std::printf("Press Enter to stop...\n");
        std::fflush(stdout);

        (void)std::getchar();
        int const close_status = server.stop(5000u);
        if (close_status != 0) {
            std::fprintf(stderr, "Server shutdown returned status %d\n", close_status);
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    } catch (std::exception const& err) {
        std::fprintf(stderr, "RulesForge HTTP server failed: %s\n", err.what());
        return EXIT_FAILURE;
    }
}
