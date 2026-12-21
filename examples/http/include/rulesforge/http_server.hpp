#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace rulesforge::web_editor {

struct HttpServerConfig {
    std::string host = "127.0.0.1";
    // Port 0 selects an OS-assigned ephemeral port (query via port()).
    uint16_t port = 8080u;
    // Directory containing index.html, rfl-language.js, app.js, styles.css.
    // Empty uses RULESFORGE_WEB_EDITOR_DEFAULT_WEB_ROOT.
    std::string web_root;
    std::size_t worker_threads = 2u;
    bool enable_cors = true;
    // Configure both paths to enable rule execution for a trusted bundle.
    std::string program_bundle;
    std::string rhs_wasm;
};

// CHttp::App-backed HTTP API & Web Editor server for RulesForge.
// Explicit lifecycle: start() -> port() -> stop(). Non-copyable.
class RulesForgeHttpServer {
public:
    RulesForgeHttpServer();
    ~RulesForgeHttpServer() noexcept;

    RulesForgeHttpServer(RulesForgeHttpServer const&) = delete;
    RulesForgeHttpServer& operator=(RulesForgeHttpServer const&) = delete;

    // Initializes and starts the CHttp::App server. Throws std::runtime_error on failure.
    void start(HttpServerConfig const& config);

    // Returns the bound TCP port (0 if not running).
    uint16_t port() const noexcept;

    bool running() const noexcept;

    // Explicitly drains and stops the server. Returns 0 (SALTS_OK) on clean shutdown.
    int stop(uint32_t timeout_ms = 5000u) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rulesforge::web_editor
