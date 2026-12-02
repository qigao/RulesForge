#include "rulesforge/http_api_service.hpp"
#include "rulesforge/http_server.hpp"

#include <chttp_app/application.h>
#include <http_client/http.h>
#include <json_parser.h>
#include "tinytest.hpp"

#include <memory>
#include <string>
#include <string_view>

namespace {

using JsonOwner = std::unique_ptr<json_value_t, decltype(&json_free)>;

struct HttpClientGuard {
    chttp_client client{};

    HttpClientGuard() {
        auto defaults = chttp_application_config_default();
        defaults.http.network.max_send_bytes = 512u * 1024u;
        defaults.http.network.command_buffer_bytes = 1024u * 1024u;

        chttp_client_config cfg{};
        cfg.network = defaults.http.network;
        cfg.request_capacity = 4u;
        cfg.max_start_line_bytes = 256u;
        cfg.max_header_count = 32u;
        cfg.max_header_bytes = 8192u;
        cfg.max_request_body_bytes = 256u * 1024u;
        cfg.max_response_body_bytes = 256u * 1024u;
        cfg.max_informational_responses = 4u;

        int const status = chttp_client_init(&client, &cfg);
        if (status != SALTS_OK) {
            throw std::runtime_error("chttp_client_init failed: " + std::to_string(status));
        }
    }

    ~HttpClientGuard() {
        if (client.impl != nullptr) {
            (void)chttp_client_destroy(&client, 5000u);
        }
    }
};

struct ClientReply {
    int status = -1;
    unsigned int http_status = 0u;
    std::string content_type;
    std::string body;
};

ClientReply http_get(HttpClientGuard& guard, uint16_t port, char const* target) {
    std::string const uri = "tcp://127.0.0.1:" + std::to_string(port);
    std::string const authority = "127.0.0.1:" + std::to_string(port);

    chttp_options opts{};
    opts.connection_uri = uri.c_str();
    opts.authority = authority.c_str();
    opts.target = target;
    opts.timeout_ms = 5000u;
    opts.protocol = CHTTP_HTTP_1_1;

    chttp_response resp{};
    chttp_error err{};
    ClientReply out;
    out.status = chttp_get(&guard.client, &opts, &resp, &err);
    if (out.status == SALTS_OK) {
        out.http_status = resp.status_code;
        if (char const* ct = chttp_response_header(&resp, "Content-Type")) {
            out.content_type = ct;
        }
        if (resp.body && resp.body_size > 0u) {
            out.body.assign(static_cast<char const*>(resp.body), resp.body_size);
        }
        chttp_response_destroy(&resp);
    }
    return out;
}

ClientReply http_post_json(HttpClientGuard& guard,
                           uint16_t port,
                           char const* target,
                           std::string const& json_body) {
    std::string const uri = "tcp://127.0.0.1:" + std::to_string(port);
    std::string const authority = "127.0.0.1:" + std::to_string(port);

    chttp_header headers[] = {{"Content-Type", "application/json"}};
    chttp_options opts{};
    opts.connection_uri = uri.c_str();
    opts.authority = authority.c_str();
    opts.target = target;
    opts.headers = headers;
    opts.header_count = 1u;
    opts.body = json_body.data();
    opts.body_size = json_body.size();
    opts.timeout_ms = 5000u;
    opts.protocol = CHTTP_HTTP_1_1;

    chttp_response resp{};
    chttp_error err{};
    ClientReply out;
    out.status = chttp_post(&guard.client, &opts, &resp, &err);
    if (out.status == SALTS_OK) {
        out.http_status = resp.status_code;
        if (char const* ct = chttp_response_header(&resp, "Content-Type")) {
            out.content_type = ct;
        }
        if (resp.body && resp.body_size > 0u) {
            out.body.assign(static_cast<char const*>(resp.body), resp.body_size);
        }
        chttp_response_destroy(&resp);
    }
    return out;
}

} // namespace

suite("RulesForgeHttpApi") {
    it("validates RFL, virtual imports, .schema, decision tables, and malformed requests in service layer") {
        // Malformed JSON -> 400 Bad Request
        {
            auto resp = rulesforge::http_api::HttpApiService::validate_rfl("{not json");
            check(resp.status_code == 400u);
            check(resp.body.find("\"ok\":false") != std::string::npos);
        }

        // Unknown field -> 400 Bad Request (fail fast)
        {
            auto resp = rulesforge::http_api::HttpApiService::validate_rfl(
                R"({"source":"package p","unknown_key":123})");
            check(resp.status_code == 400u);
            check(resp.body.find("Unknown JSON field") != std::string::npos);
        }

        // Valid RFL with full KnowledgeBase verification
        {
            auto resp = rulesforge::http_api::HttpApiService::validate_rfl(
                R"({"source":"package com.test\ndeclare Order\n  total: double\nend\nrule \"R1\"\nwhen\n  $o: Order(total > 10)\nthen\n  halt\nend\n","source_name":"test.rfl","verify_knowledge_base":true})");
            check(resp.status_code == 200u);
            JsonOwner parsed(json_parse(resp.body.data(), resp.body.size()), &json_free);
            check(parsed != nullptr);
            check(resp.body.find("\"ok\":true") != std::string::npos);
            check(resp.body.find("\"name\":\"R1\"") != std::string::npos);
        }
    }

    it("serves full HTTP API and Web Editor assets over CHttp::App end-to-end") {
        rulesforge::http_api::RulesForgeHttpServer server;
        rulesforge::http_api::HttpServerConfig cfg;
        cfg.host = "127.0.0.1";
        cfg.port = 0u;
        cfg.worker_threads = 2u;
        server.start(cfg);

        uint16_t const port = server.port();
        check(server.running());
        check(port > 0u);

        HttpClientGuard client;

        // 1. GET /api/v1/health
        {
            auto reply = http_get(client, port, "/api/v1/health");
            check(reply.status == SALTS_OK);
            check(reply.http_status == 200u);
            check(reply.body.find("\"status\":\"ok\"") != std::string::npos);
            check(reply.body.find("\"engine\":\"RulesForge\"") != std::string::npos);
        }

        // 2. POST /api/v1/rfl/validate with in-memory DataBind .schema and virtual import
        {
            std::string const req = R"({
                "source_name": "rules/pricing.rfl",
                "source": "package com.shop\nimport common.alerts\nimport schema \"../schemas/order.schema\"\nrule \"VipOrder\"\nsalience 15\nwhen\n  $o: Order(total >= 1000.0 && status == OrderStatus.PAID)\nthen\n  insert PricingAlert { message = \"vip\" }\nend\n",
                "rfl_files": {
                    "common/alerts.rfl": "declare PricingAlert\n  message: String\nend\n"
                },
                "schemas": {
                    "schemas/order.schema": "schema Shop [id(1), version(1), byte_order(little)];\nenum OrderStatus <uint8> { PENDING = 0; PAID = 1; }\nmessage Order { int64 id; double total; OrderStatus status; }\n"
                },
                "verify_knowledge_base": true
            })";
            auto reply = http_post_json(client, port, "/api/v1/rfl/validate", req);
            check(reply.status == SALTS_OK);
            check(reply.http_status == 200u);
            JsonOwner parsed(json_parse(reply.body.data(), reply.body.size()), &json_free);
            check(parsed != nullptr);
            check(reply.body.find("\"ok\":true") != std::string::npos);
            check(reply.body.find("\"from_schema\":true") != std::string::npos);
            check(reply.body.find("\"name\":\"VipOrder\"") != std::string::npos);
        }

        // 3. POST /api/v1/rfl/validate reports schema field errors cleanly
        {
            std::string const req = R"({
                "source_name": "main.rfl",
                "source": "import schema \"order.schema\"\nrule \"Bad\"\nwhen\n  $o: Order(no_such_field > 1)\nthen\n  halt\nend\n",
                "schemas": {
                    "order.schema": "schema Shop [id(1), version(1), byte_order(little)];\nmessage Order { int64 id; }\n"
                }
            })";
            auto reply = http_post_json(client, port, "/api/v1/rfl/validate", req);
            check(reply.status == SALTS_OK);
            check(reply.http_status == 200u);
            check(reply.body.find("\"ok\":false") != std::string::npos);
            check(reply.body.find("\"errors\":[{") != std::string::npos);
        }

        // 4. POST /api/v1/decision-table/validate generates RFL and validates it
        {
            std::string const req = R"({
                "source_name": "offers.csv",
                "csv": "PACKAGE,com.dt\nDECLARE,Customer,\"balance: double\"\nDECLARE,Offer,\"msg: String\"\n,CONDITION: Customer(balance > $1),\"ACTION: insert Offer { msg = \"\"$1\"\" }\"\nGoldOffer,5000,Gold\n",
                "verify_knowledge_base": true
            })";
            auto reply = http_post_json(client, port, "/api/v1/decision-table/validate", req);
            check(reply.status == SALTS_OK);
            check(reply.http_status == 200u);
            check(reply.body.find("\"ok\":true") != std::string::npos);
            check(reply.body.find("\"name\":\"GoldOffer\"") != std::string::npos);
            check(reply.body.find("\"generated_rfl\":\"") != std::string::npos);
        }

        // 5. POST /api/v1/rfl/tokenize returns canonical lexer tokens
        {
            std::string const req = R"({"source":"rule \"T\"\nwhen\n  $o: Order(x == 1)\nthen\n  halt\nend\n"})";
            auto reply = http_post_json(client, port, "/api/v1/rfl/tokenize", req);
            check(reply.status == SALTS_OK);
            check(reply.http_status == 200u);
            check(reply.body.find("\"kind\":\"RULE\"") != std::string::npos);
            check(reply.body.find("\"text\":\"halt\"") != std::string::npos);
            check(reply.body.find("\"kind\":\"IDENTIFIER\"") != std::string::npos);
        }

        // 6. GET Web Editor static assets (HTML, full dsl.md Monaco language JS, app JS, CSS)
        {
            auto html = http_get(client, port, "/");
            check(html.status == SALTS_OK);
            check(html.http_status == 200u);
            check(html.content_type.find("text/html") != std::string::npos);
            check(html.body.find("RulesForge Studio") != std::string::npos);

            auto lang_js = http_get(client, port, "/assets/rfl-language.js");
            check(lang_js.status == SALTS_OK);
            check(lang_js.http_status == 200u);
            check(lang_js.body.find("registerRulesForgeLanguages") != std::string::npos);
            check(lang_js.body.find("agenda-group") != std::string::npos);
            check(lang_js.body.find("insertLogical") != std::string::npos);

            auto app_js = http_get(client, port, "/assets/app.js");
            check(app_js.status == SALTS_OK);
            check(app_js.http_status == 200u);
            check(app_js.body.find("/api/v1/rfl/validate") != std::string::npos);

            auto css = http_get(client, port, "/assets/styles.css");
            check(css.status == SALTS_OK);
            check(css.http_status == 200u);
            check(css.body.find("--bg-root") != std::string::npos);
        }

        check(server.stop(5000u) == SALTS_OK);
        check(!server.running());
    }
}
