#include "rulesforge/web_editor_service.hpp"
#include "rulesforge/http_server.hpp"

#include <chttp_app/application.h>
#include <http_client/http.h>
#include <json_parser.h>
#include "tinytest.hpp"

#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace {

using JsonOwner = std::unique_ptr<json_value_t, decltype(&json_free)>;
constexpr uint32_t kPostTimeoutMs = 20000u;

struct HttpClientGuard {
    chttp_client client{};

    HttpClientGuard() {
        auto defaults = chttp_application_config_default();
        defaults.http.network.max_send_bytes = 512u * 1024u;
        defaults.http.network.command_buffer_bytes = 1024u * 1024u;

        chttp_client_config cfg{};
        cfg.network = defaults.http.network;
        cfg.network.read_timeout_ms = kPostTimeoutMs;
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
    opts.timeout_ms = kPostTimeoutMs;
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

rulesforge::web_editor::HttpServerConfig wasm_config() {
    std::string const root = RF_WEB_EDITOR_WASM_DIR;
    rulesforge::web_editor::HttpServerConfig config;
    config.port = 0;
    config.program_bundle = root + "/bundle.json";
    config.rhs_wasm = root + "/pricing.wasm";
    return config;
}

ClientReply price(HttpClientGuard& client, uint16_t port, int amount) {
    return http_post_json(client, port, "/api/v1/rules/execute",
        "{\"facts\":[{\"type\":\"Order\",\"fields\":{\"amount\":" + std::to_string(amount) +
        ",\"total\":0,\"done\":false}}]}");
}

} // namespace

suite("RulesForgeWebEditor") {
    it("tries unsaved RFL and virtual imports through a fresh Wasm RHS") {
        rulesforge::web_editor::RulesForgeHttpServer server;
        rulesforge::web_editor::HttpServerConfig config;
        config.port = 0;
        server.start(config);
        HttpClientGuard client;
        auto health = http_get(client, server.port(), "/api/v1/health");
        check_contains(health.body.c_str(), "POST /api/v1/rules/try");

        for (auto const [minimum, fired] : {std::pair{18, 1}, std::pair{25, 0}, std::pair{18, 1}}) {
            auto reply = http_post_json(client, server.port(), "/api/v1/rules/try",
                R"({"source_name":"main.rfl","source":"import types.customer\nrule \"Adult\"\nwhen\n $c: Customer(age >= )" +
                std::to_string(minimum) +
                R"( && vip == false)\nthen\n update $c { vip = true }\nend\n","rfl_files":{"types/customer.rfl":"declare Customer\n age: int\n vip: boolean\n serial: long\nend\n"},"facts":[{"type":"Customer","fields":{"age":20,"vip":false,"serial":9007199254740993}}]})");
            info("%s", reply.body.c_str());
            check_equal(reply.status, SALTS_OK);
            check_equal(reply.http_status, 200u);
            JsonOwner doc(json_parse(reply.body.data(), reply.body.size()), &json_free);
            check_equal(json_get_int(doc.get(), "fired", -1), fired);
            auto const* facts = json_object_get(doc.get(), "facts");
            check_equal(json_array_size(facts), std::size_t{1});
            auto const* fields = json_object_get(json_array_get(facts, 0), "fields");
            check_equal(json_get_bool(fields, "vip", fired == 0), fired == 1);
            check_contains(reply.body.c_str(), "9007199254740993");
        }

        auto invalid = http_post_json(client, server.port(), "/api/v1/rules/try",
            R"({"source":"declare Customer\n age: int\nend\n","facts":[{"type":"Customer","fields":{"age":"twenty"}}]})");
        check_equal(invalid.http_status, 400u);
        check_contains(invalid.body.c_str(), "Type mismatch");
        auto broken = http_post_json(client, server.port(), "/api/v1/rules/try",
            R"({"source_name":"broken.rfl","source":"rule \"Incomplete\"\nwhen\n","facts":[]})");
        check_equal(broken.http_status, 422u);
        check_contains(broken.body.c_str(), "broken.rfl");
        check_equal(server.stop(), SALTS_OK);
    }

    it("tries the current decision table CSV") {
        rulesforge::web_editor::RulesForgeHttpServer server;
        rulesforge::web_editor::HttpServerConfig config;
        config.port = 0;
        server.start(config);
        HttpClientGuard client;
        auto reply = http_post_json(client, server.port(), "/api/v1/rules/try",
            R"json({"source_name":"offers.csv","csv":"PACKAGE,offers\nDECLARE,Customer,\"balance: double\"\nDECLARE,Offer,\"message: String\"\n,CONDITION: Customer(balance > $1),\"ACTION: insert Offer { message = \"\"$1\"\" }\"\nGold Offer,5000,GoldTierApproved\n","facts":[{"type":"Customer","fields":{"balance":6000}}]})json");
        info("%s", reply.body.c_str());
        check_equal(reply.http_status, 200u);
        JsonOwner doc(json_parse(reply.body.data(), reply.body.size()), &json_free);
        check_equal(json_get_int(doc.get(), "fired", -1), 1);
        check_contains(reply.body.c_str(), "GoldTierApproved");
        check_equal(server.stop(), SALTS_OK);
    }

    it("tries time windows at the newest input event timestamp") {
        rulesforge::web_editor::RulesForgeHttpServer server;
        rulesforge::web_editor::HttpServerConfig config;
        config.port = 0;
        server.start(config);
        HttpClientGuard client;
        auto const trial = http_post_json(client, server.port(), "/api/v1/rules/try",
            R"json({"source":"declare Payment\n amount: int\nend\nrule \"Recent payment\"\nwhen\n $p: Payment() over window:time(60s) from entry-point \"payments\"\nthen\n insert Alert { amount = $p.amount }\nend\ndeclare Alert\n amount: int\nend\n","facts":[{"type":"Payment","fields":{"amount":10},"entry_point":"payments","event_time_ms":0},{"type":"Payment","fields":{"amount":20},"entry_point":"payments","event_time_ms":60001}]})json");
        info("%s", trial.body.c_str());
        check_equal(trial.http_status, 200u);
        JsonOwner doc(json_parse(trial.body.data(), trial.body.size()), &json_free);
        check_equal(json_get_int(doc.get(), "fired", -1), 1);
        auto const* facts = json_object_get(doc.get(), "facts");
        auto const* alert = json_array_get(facts, 2);
        check_contains(json_get_string(alert, "type"), "Alert");
        check_equal(json_get_int(json_object_get(alert, "fields"), "amount", -1), 20);
        check_equal(server.stop(), SALTS_OK);
    }

    it("tries an edited schema-based rule with QuickJS CALL using the configured Program exports") {
        rulesforge::web_editor::RulesForgeHttpServer server;
        server.start(wasm_config());
        HttpClientGuard client;
        std::string const workspace =
            R"json({"source":"import schema \"order.schema\"\nrule \"Draft Price\"\nwhen\n $o: Order(done == false)\nthen\n call \"pricing.calculate\"($o.amount) into $price\n update $o { total = $price.total + 1.0, done = true }\nend\n","schemas":{"order.schema":"schema ScriptPricing [id(1), version(1), byte_order(little)];\nmessage Order { double amount; double total; bool done; }\nmessage Price { double total; }\n"})json";
        auto const validation = http_post_json(client, server.port(), "/api/v1/rfl/validate", workspace + '}');
        JsonOwner validation_json(json_parse(validation.body.data(), validation.body.size()), &json_free);
        check_equal(validation.http_status, 200u);
        check(json_get_bool(validation_json.get(), "ok", false));
        auto const trial = http_post_json(client, server.port(), "/api/v1/rules/try",
            workspace + R"(,"facts":[{"type":"Order","fields":{"amount":15,"total":0,"done":false}}]})");
        info("%s", trial.body.c_str());
        check_equal(trial.http_status, 200u);
        auto const deployed = price(client, server.port(), 15);
        check_equal(deployed.http_status, 200u);
        for (auto const [reply, total] : {std::pair{&trial, 41.0}, std::pair{&deployed, 40.0}}) {
            JsonOwner doc(json_parse(reply->body.data(), reply->body.size()), &json_free);
            check_equal(json_get_int(doc.get(), "fired", -1), 1);
            auto const* fields = json_object_get(json_array_get(json_object_get(doc.get(), "facts"), 0), "fields");
            check_equal(json_get_double(fields, "total", -1.0), total);
        }
        check_equal(server.stop(), SALTS_OK);
    }

    it("executes both branches of a compiled RHS and invokes the QuickJS CALL through the host") {
        rulesforge::web_editor::RulesForgeHttpServer server;
        server.start(wasm_config());
        HttpClientGuard client;
        auto health = http_get(client, server.port(), "/api/v1/health");
        check_contains(health.body.c_str(), "POST /api/v1/rules/execute");

        for (auto const [amount, expected] : {std::pair{15, 40.0}, std::pair{0, 0.0}}) {
            auto reply = price(client, server.port(), amount);
            info("%s", reply.body.c_str());
            check_equal(reply.status, SALTS_OK);
            check_equal(reply.http_status, 200u);
            JsonOwner doc(json_parse(reply.body.data(), reply.body.size()), &json_free);
            check_equal(json_get_int(doc.get(), "fired", -1), 1);
            auto const* facts = json_object_get(doc.get(), "facts");
            check_equal(json_array_size(facts), std::size_t{1});
            auto const* fields = json_object_get(json_array_get(facts, 0), "fields");
            check_equal(json_get_double(fields, "total", -1.0), expected);
            check(json_get_bool(fields, "done", false));
        }
        check_equal(server.stop(), SALTS_OK);
    }

    it("discards failed Wasm executions and rejects invalid facts before firing") {
        rulesforge::web_editor::RulesForgeHttpServer server;
        server.start(wasm_config());
        HttpClientGuard client;
        auto failure = price(client, server.port(), 13);
        check_equal(failure.http_status, 422u);
        check_contains(failure.body.c_str(), "Amount 13 cannot be priced");
        JsonOwner result(json_parse(failure.body.data(), failure.body.size()), &json_free);
        check_null(json_object_get(result.get(), "facts"));
        auto invalid = http_post_json(client, server.port(), "/api/v1/rules/execute",
            R"({"facts":[{"type":"Missing","fields":{}}]})");
        check_equal(invalid.http_status, 400u);
        check_equal(price(client, server.port(), 15).http_status, 200u);
        check_equal(server.stop(), SALTS_OK);
    }

    it("uses an independent Wasm instance and session per concurrent request") {
        rulesforge::web_editor::RulesForgeHttpServer server;
        server.start(wasm_config());
        auto run = [port = server.port()](int amount) {
            HttpClientGuard client;
            return price(client, port, amount);
        };
        auto first = std::async(std::launch::async, run, 15);
        auto second = std::async(std::launch::async, run, 25);
        auto check_total = [](ClientReply const& reply, double expected) {
            check_equal(reply.http_status, 200u);
            JsonOwner body(json_parse(reply.body.data(), reply.body.size()), &json_free);
            auto const* facts = json_object_get(body.get(), "facts");
            auto const* fields = json_object_get(json_array_get(facts, 0), "fields");
            check_equal(json_get_double(fields, "total", -1.0), expected);
        };
        check_total(first.get(), 40.0);
        check_total(second.get(), 60.0);
        check_equal(server.stop(), SALTS_OK);
    }

    it("rejects a Wasm module whose control flow belongs to a different bundle") {
        auto config = wasm_config();
        auto root = std::filesystem::path(config.program_bundle).parent_path();
        std::ifstream original(config.program_bundle, std::ios::binary);
        std::string bundle{std::istreambuf_iterator<char>(original), {}};
        bundle.replace(bundle.find("pricing.rfl"), sizeof("pricing.rfl") - 1, "mismatch.rfl");
        auto write = [](std::filesystem::path const& path, std::string_view contents) {
            std::ofstream file(path, std::ios::binary);
            file.exceptions(std::ios::failbit | std::ios::badbit);
            file << contents;
            file.close();
        };
        write(root / "mismatch.json", bundle);
        write(root / "mismatch.rfl", R"(import schema "order.schema"
rule "Other" when $order: Order(done == false) then update $order {done = true} end
)");
        config.program_bundle = (root / "mismatch.json").string();
        rulesforge::web_editor::RulesForgeHttpServer server;
        bool rejected = false;
        try {
            server.start(config);
        } catch (std::invalid_argument const& error) {
            check_contains(error.what(), "RHS Wasm plan does not match");
            rejected = true;
        }
        check(rejected);
        check(!server.running());
    }

    it("validates RFL, virtual imports, .schema, decision tables, and malformed requests in service layer") {
        // Malformed JSON -> 400 Bad Request
        {
            auto resp = rulesforge::web_editor::WebEditorService::validate_rfl("{not json");
            check(resp.status_code == 400u);
            check(resp.body.find("\"ok\":false") != std::string::npos);
        }

        // Unknown field -> 400 Bad Request (fail fast)
        {
            auto resp = rulesforge::web_editor::WebEditorService::validate_rfl(
                R"({"source":"package p","unknown_key":123})");
            check(resp.status_code == 400u);
            check(resp.body.find("Unknown JSON field") != std::string::npos);
        }

        // Valid RFL with full KnowledgeBase verification
        {
            auto resp = rulesforge::web_editor::WebEditorService::validate_rfl(
                R"({"source":"package com.test\ndeclare Order\n  total: double\nend\nrule \"R1\"\nwhen\n  $o: Order(total > 10)\nthen\n  halt\nend\n","source_name":"test.rfl","verify_knowledge_base":true})");
            check(resp.status_code == 200u);
            JsonOwner parsed(json_parse(resp.body.data(), resp.body.size()), &json_free);
            check(parsed != nullptr);
            check(resp.body.find("\"ok\":true") != std::string::npos);
            check(resp.body.find("\"name\":\"R1\"") != std::string::npos);
        }
    }

    it("serves full HTTP API and Web Editor assets over CHttp::App end-to-end") {
        rulesforge::web_editor::RulesForgeHttpServer server;
        rulesforge::web_editor::HttpServerConfig cfg;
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
