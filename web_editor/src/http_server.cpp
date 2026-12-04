#include "rulesforge/http_server.hpp"

#include "rulesforge/web_editor_service.hpp"
#include "wasm_execution.hpp"

#include <chttp_app/application.hpp>
#include <cmeta/data_reflect.h>
#include <file/fs.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

constexpr std::size_t kMaxConnections = 32u;
constexpr std::size_t kMaxCommands = 128u;
constexpr std::size_t kMaxHeaders = 32u;
constexpr std::size_t kMaxHeaderBytes = 8192u;
constexpr std::size_t kMaxPayloadBytes = 2u * 1024u * 1024u;
constexpr std::size_t kMaxSendBytes = kMaxPayloadBytes + kMaxHeaderBytes + 16u * 1024u;
constexpr std::size_t kCommandBufferBytes = 4u * 1024u * 1024u;
constexpr std::size_t kBufferCapacityBytes = 32u * 1024u * 1024u;
constexpr uint32_t kIoTimeoutMs = 10000u;

struct StaticRouteSpec {
    char const* route_path;
    char const* file_name;
    char const* content_type;
};

constexpr std::array<StaticRouteSpec, 5> kStaticRoutes = {{
    {"/", "index.html", "text/html; charset=utf-8"},
    {"/index.html", "index.html", "text/html; charset=utf-8"},
    {"/assets/rfl-language.js", "rfl-language.js", "text/javascript; charset=utf-8"},
    {"/assets/app.js", "app.js", "text/javascript; charset=utf-8"},
    {"/assets/styles.css", "styles.css", "text/css; charset=utf-8"},
}};

struct RulesForgeApiController {
    int ready = 0;
    chttp_server_file_options const* static_files = nullptr;
    std::size_t static_file_count = 0u;
    rulesforge::web_editor::WasmExecutionService* execution = nullptr;
};

cmeta_reflect_data(RulesForgeApiController,
                   "rulesforge.http.ApiController",
                   cmeta_field(int, ready));
cmeta_component_empty(RulesForgeApiComponent);

int send_api_response(chttp_invocation const* invocation,
                      rulesforge::web_editor::HttpApiResponse const& resp) {
    return chttp_invocation_respond(invocation,
                                    resp.status_code,
                                    resp.content_type.c_str(),
                                    resp.body.data(),
                                    resp.body.size());
}

std::string_view request_body_view(chttp_server_request_view const* request) {
    if (!request || !request->body || request->body_size == 0u) {
        return {};
    }
    return std::string_view(static_cast<char const*>(request->body), request->body_size);
}

CHTTP_ACTION(rf_http_health);
int rf_http_health(void* self, chttp_invocation const* invocation) {
    auto const& controller = *static_cast<RulesForgeApiController const*>(self);
    return send_api_response(invocation,
        rulesforge::web_editor::WebEditorService::health(controller.execution != nullptr));
}

CHTTP_ACTION(rf_http_execute_rules);
int rf_http_execute_rules(void* self, chttp_invocation const* invocation) {
    auto& controller = *static_cast<RulesForgeApiController*>(self);
    return send_api_response(invocation,
        controller.execution->execute(request_body_view(chttp_invocation_request(invocation))));
}

CHTTP_ACTION(rf_http_try_draft);
int rf_http_try_draft(void* self, chttp_invocation const* invocation) {
    auto const& controller = *static_cast<RulesForgeApiController const*>(self);
    return send_api_response(invocation,
        rulesforge::web_editor::try_draft(request_body_view(chttp_invocation_request(invocation)), controller.execution));
}

CHTTP_ACTION(rf_http_validate_rfl);
int rf_http_validate_rfl(void* self, chttp_invocation const* invocation) {
    auto const& controller = *static_cast<RulesForgeApiController const*>(self);
    auto const* req = chttp_invocation_request(invocation);
    if (!req) {
        return SALTS_EINVAL;
    }
    return send_api_response(invocation,
        rulesforge::web_editor::validate_workspace(
            request_body_view(req), rulesforge::web_editor::WorkspaceSource::Rfl, controller.execution));
}

CHTTP_ACTION(rf_http_validate_decision_table);
int rf_http_validate_decision_table(void* self, chttp_invocation const* invocation) {
    auto const& controller = *static_cast<RulesForgeApiController const*>(self);
    auto const* req = chttp_invocation_request(invocation);
    if (!req) {
        return SALTS_EINVAL;
    }
    return send_api_response(invocation,
        rulesforge::web_editor::validate_workspace(
            request_body_view(req), rulesforge::web_editor::WorkspaceSource::Csv, controller.execution));
}

CHTTP_ACTION(rf_http_tokenize_rfl);
int rf_http_tokenize_rfl(void* self, chttp_invocation const* invocation) {
    (void)self;
    auto const* req = chttp_invocation_request(invocation);
    if (!req) {
        return SALTS_EINVAL;
    }
    return send_api_response(invocation,
                             rulesforge::web_editor::WebEditorService::tokenize_rfl(
                                 request_body_view(req)));
}

CHTTP_ACTION(rf_http_static_asset);
int rf_http_static_asset(void* self, chttp_invocation const* invocation) {
    auto const* controller = static_cast<RulesForgeApiController const*>(self);
    auto const* req = chttp_invocation_request(invocation);
    if (!controller || !req || !req->path) {
        return SALTS_EINVAL;
    }
    for (std::size_t i = 0; i < kStaticRoutes.size() && i < controller->static_file_count; ++i) {
        if (std::strcmp(req->path, kStaticRoutes[i].route_path) == 0) {
            return chttp_invocation_serve_file(invocation, &controller->static_files[i]);
        }
    }
    static char const kNotFound[] = "{\"error\":\"Not found\"}";
    return chttp_invocation_respond(invocation,
                                    404u,
                                    "application/json; charset=utf-8",
                                    kNotFound,
                                    sizeof(kNotFound) - 1u);
}

static char const* const kCorsOrigins[] = {"*"};

} // namespace

namespace rulesforge::web_editor {

struct RulesForgeHttpServer::Impl {
    // Members declared before `application` outlive HTTP worker drain during destruction.
    std::string host;
    std::array<std::string, kStaticRoutes.size()> static_paths;
    std::array<chttp_server_file_options, kStaticRoutes.size()> static_options{};
    std::unique_ptr<WasmExecutionService> execution;
    std::function<std::unique_ptr<RulesForgeApiController>(cmeta_data_desc const*,
                                                           void const*,
                                                           salts_configurator_dependency const*,
                                                           std::size_t)>
        factory;
    std::unique_ptr<chttp::Bean<RulesForgeApiController, decltype(factory)>> bean;
    salts_configurator_deployment deployment{};
    std::array<chttp_action, 11> actions{};
    chttp_controller controller{};
    chttp_web_security_policy security = CHTTP_WEB_SECURITY_POLICY_INIT;
    chttp_server_cors_options cors{};
    chttp::Application application;
    uint16_t bound_port = 0u;
    bool running = false;
};

RulesForgeHttpServer::RulesForgeHttpServer() = default;

RulesForgeHttpServer::~RulesForgeHttpServer() noexcept {
    (void)stop(5000u);
}

void RulesForgeHttpServer::start(HttpServerConfig const& config) {
    if (impl_ && impl_->running) {
        throw std::logic_error("RulesForgeHttpServer is already running.");
    }
    if (config.host.empty()) {
        throw std::invalid_argument("HttpServerConfig.host must not be empty.");
    }
    if (config.worker_threads == 0u) {
        throw std::invalid_argument("HttpServerConfig.worker_threads must be >= 1.");
    }
    if (config.program_bundle.empty() != config.rhs_wasm.empty()) {
        throw std::invalid_argument("Configure both the Program bundle and the RHS Wasm module.");
    }

    std::string const web_root =
        config.web_root.empty() ? std::string(RULESFORGE_WEB_EDITOR_DEFAULT_WEB_ROOT) : config.web_root;

    auto next = std::make_unique<Impl>();
    next->host = config.host;
    if (!config.program_bundle.empty()) {
        next->execution = std::make_unique<WasmExecutionService>(config.program_bundle, config.rhs_wasm);
    }

    for (std::size_t i = 0; i < kStaticRoutes.size(); ++i) {
        std::filesystem::path asset_path = std::filesystem::path(web_root) / kStaticRoutes[i].file_name;
        next->static_paths[i] = asset_path.generic_string();

        fs_stat_t metadata{};
        if (fs_stat(next->static_paths[i].c_str(), &metadata) != SALTS_OK || !metadata.is_file ||
            metadata.size > kMaxPayloadBytes) {
            throw std::runtime_error("Web editor asset must be a readable regular file <= 2 MiB: " +
                                     next->static_paths[i]);
        }

        next->static_options[i].path = next->static_paths[i].c_str();
        next->static_options[i].content_type = kStaticRoutes[i].content_type;
        next->static_options[i].etag = nullptr;
    }

    auto* raw_next = next.get();
    next->factory = [raw_next](cmeta_data_desc const*,
                               void const*,
                               salts_configurator_dependency const*,
                               std::size_t) {
        auto ctrl = std::make_unique<RulesForgeApiController>();
        ctrl->ready = 1;
        ctrl->static_files = raw_next->static_options.data();
        ctrl->static_file_count = raw_next->static_options.size();
        ctrl->execution = raw_next->execution.get();
        return ctrl;
    };

    next->bean = std::make_unique<chttp::Bean<RulesForgeApiController, decltype(next->factory)>>(
        cmeta_component_meta(RulesForgeApiComponent),
        cmeta_reflected_data(RulesForgeApiController),
        next->factory);

    next->deployment = next->bean->deployment();
    next->actions = {{
        chttp::mapping<rf_http_health>(
            CHTTP_METHOD_GET, "/api/v1/health", FunctionAbi(rf_http_health)),
        chttp::mapping<rf_http_validate_rfl>(
            CHTTP_METHOD_POST, "/api/v1/rfl/validate", FunctionAbi(rf_http_validate_rfl)),
        chttp::mapping<rf_http_validate_decision_table>(
            CHTTP_METHOD_POST,
            "/api/v1/decision-table/validate",
            FunctionAbi(rf_http_validate_decision_table)),
        chttp::mapping<rf_http_tokenize_rfl>(
            CHTTP_METHOD_POST, "/api/v1/rfl/tokenize", FunctionAbi(rf_http_tokenize_rfl)),
        chttp::mapping<rf_http_static_asset>(
            CHTTP_METHOD_GET, "/", FunctionAbi(rf_http_static_asset)),
        chttp::mapping<rf_http_static_asset>(
            CHTTP_METHOD_GET, "/index.html", FunctionAbi(rf_http_static_asset)),
        chttp::mapping<rf_http_static_asset>(
            CHTTP_METHOD_GET, "/assets/rfl-language.js", FunctionAbi(rf_http_static_asset)),
        chttp::mapping<rf_http_static_asset>(
            CHTTP_METHOD_GET, "/assets/app.js", FunctionAbi(rf_http_static_asset)),
        chttp::mapping<rf_http_static_asset>(
            CHTTP_METHOD_GET, "/assets/styles.css", FunctionAbi(rf_http_static_asset)),
        chttp::mapping<rf_http_try_draft>(
            CHTTP_METHOD_POST, "/api/v1/rules/try", FunctionAbi(rf_http_try_draft)),
        chttp::mapping<rf_http_execute_rules>(
            CHTTP_METHOD_POST, "/api/v1/rules/execute", FunctionAbi(rf_http_execute_rules)),
    }};

    next->controller = chttp_controller{
        "RulesForgeApiComponent",
        cmeta_reflected_data(RulesForgeApiController),
        next->actions.data(),
        next->actions.size() - (next->execution ? 0u : 1u),
        nullptr,
        0u,
        nullptr,
        0u,
        nullptr,
        0u,
    };

    chttp_application_config app_cfg = chttp_application_config_default();
    app_cfg.http.host = next->host.c_str();
    app_cfg.http.port = config.port;
    app_cfg.http.backlog = kMaxConnections;
    app_cfg.http.network.connection_capacity = kMaxConnections;
    app_cfg.http.network.command_capacity = kMaxCommands;
    app_cfg.http.network.request_capacity = kMaxCommands;
    app_cfg.http.network.completion_batch_capacity = kMaxConnections;
    app_cfg.http.network.event_capacity = kMaxCommands;
    app_cfg.http.network.max_send_bytes = kMaxSendBytes;
    app_cfg.http.network.command_buffer_bytes = kCommandBufferBytes;
    app_cfg.http.network.receive_buffer_bytes = kMaxHeaderBytes;
    app_cfg.http.network.connect_timeout_ms = kIoTimeoutMs;
    app_cfg.http.network.read_timeout_ms = kIoTimeoutMs;
    app_cfg.http.network.write_timeout_ms = kIoTimeoutMs;
    app_cfg.http.route_capacity = kMaxConnections;
    app_cfg.http.max_header_count = kMaxHeaders;
    app_cfg.http.max_header_bytes = kMaxHeaderBytes;
    app_cfg.http.max_request_body_bytes = kMaxPayloadBytes;
    app_cfg.http.max_response_header_count = kMaxHeaders;
    app_cfg.http.max_response_header_bytes = kMaxHeaderBytes;
    app_cfg.http.max_response_body_bytes = kMaxPayloadBytes;
    app_cfg.http.max_buffered_response_body_bytes = kMaxPayloadBytes;
    app_cfg.http.buffer_capacity_bytes = kBufferCapacityBytes;

    next->security.nosniff = true;

    next->cors.origins = kCorsOrigins;
    next->cors.origin_count = 1u;
    next->cors.methods = "GET,POST,OPTIONS";
    next->cors.allowed_headers = "Content-Type,Accept";
    next->cors.exposed_headers = nullptr;
    next->cors.max_age_seconds = 600u;
    next->cors.allow_credentials = 0;

    app_cfg.workers = chttp_worker_config{
        config.worker_threads,
        kMaxConnections,
        kBufferCapacityBytes,
        kMaxPayloadBytes,
        kMaxHeaders,
        kMaxHeaderBytes,
    };
    app_cfg.components = &next->deployment;
    app_cfg.component_count = 1u;
    app_cfg.controllers = &next->controller;
    app_cfg.controller_count = 1u;
    app_cfg.security = &next->security;
    if (config.enable_cors) {
        app_cfg.cors = &next->cors;
    }

    int status = next->application.initialize(app_cfg);
    if (status != SALTS_OK) {
        throw std::runtime_error("CHttp application initialize failed with status " +
                                 std::to_string(status));
    }

    status = next->application.start();
    if (status != SALTS_OK) {
        (void)next->application.close(5000u);
        throw std::runtime_error("CHttp application start failed with status " +
                                 std::to_string(status));
    }

    uint16_t port_out = 0u;
    status = next->application.port(port_out);
    if (status != SALTS_OK) {
        (void)next->application.close(5000u);
        throw std::runtime_error("CHttp application port query failed with status " +
                                 std::to_string(status));
    }

    next->bound_port = port_out;
    next->running = true;
    impl_ = std::move(next);
}

uint16_t RulesForgeHttpServer::port() const noexcept {
    return (impl_ && impl_->running) ? impl_->bound_port : 0u;
}

bool RulesForgeHttpServer::running() const noexcept {
    return impl_ && impl_->running;
}

int RulesForgeHttpServer::stop(uint32_t timeout_ms) noexcept {
    if (!impl_) {
        return SALTS_OK;
    }
    int status = SALTS_OK;
    if (impl_->application.valid()) {
        status = impl_->application.close(timeout_ms);
    }
    impl_->running = false;
    impl_->bound_port = 0u;
    if (status == SALTS_OK) {
        impl_.reset();
    }
    return status;
}

} // namespace rulesforge::web_editor
