#include "rfl_frontend.hpp"
#include "tinytest.hpp"

#include <string>
#include <stdexcept>

namespace {

char const* kOrderSchema = R"(
schema Ecommerce [id(1), version(1), byte_order(little)];

enum OrderStatus <uint8> {
    PENDING = 0;
    PAID = 7;
    SHIPPED = 42;
}

message Order {
    int64 id;
    double total;
    OrderStatus status;
    string tier;
}
)";

} // namespace

suite("RflFrontend") {
    it("reports cyclic RFL imports with the offending source") {
        rulesforge::VirtualWorkspace workspace;
        workspace.rfl_files["Main.rfl"] = "import shared.Second";
        workspace.rfl_files["shared/Second.rfl"] = "import Main";
        auto result = rulesforge::compile_rfl_frontend("import shared.Second", "Main.rfl", workspace);
        check(!result.ok);
        check_equal(result.errors.size(), 1u);
        check_equal(result.errors.front().file_name, std::string("Main.rfl"));
        check_contains(result.errors.front().message.c_str(), "Cyclic RFL import");
    }

    it("reports the complete nested collection type including the named enum") {
        auto result = rulesforge::compile_rfl_frontend(R"(
            package catalog
            enum Status Pending, Paid end
            declare Order routes: List<Map<String, List<Status>>> end
        )", "nested-types.rfl");
        check(result.ok);
        auto const json = rulesforge::serialize_frontend_result_json(result);
        check_contains(json.c_str(), "List<Map<String, List<catalog.Status>>>");
    }

    it("validates temporal fields and preceding unnest collection bindings") {
        const std::string declarations = R"(
            declare Item value: long end
            declare Batch rows: List<Item> end
            declare Event timestamp: long batch: Batch end
        )";
        auto valid = rulesforge::compile_rfl_frontend(declarations + R"(
            rule "Valid" when
                $e: Event($ts: timestamp && $batch: batch)
                Event(timestamp after $ts && within 1s of $e)
                $i: Item() from unnest($batch.rows)
            then halt end
        )", "access.rfl");
        if (!valid.ok && !valid.errors.empty())
            throw std::runtime_error(valid.errors[0].to_string());
        check(valid.ok);
        for (auto const* condition : {
            "Event(timestamp after $missing.timestamp)",
            "$e: Event() Event(timestamp after $e.missing)",
            "$e: Event() Event(missing after $e.timestamp)",
            "$e: Event() Event(timestamp after timestamp)",
            "Item() from unnest($missing.rows)",
            "$e: Event() Item() from unnest($e.batch.missing)",
            "$e: Event() Item() from unnest($e.timestamp)"
        }) {
            auto bad = rulesforge::compile_rfl_frontend(declarations +
                "rule \"Bad\" when " + condition + " then halt end", "access.rfl");
            if (bad.ok) throw std::runtime_error(std::string("Accepted invalid access: ") + condition);
            check(!bad.errors.empty());
        }
    }

    it("resolves declared nested and indexed leaf types across constraint, Eval, aggregate and RHS paths") {
        const std::string declarations = R"(
            declare Detail amount: long label: String end
            declare Item detail: Detail rows: List<Detail> scores: Map<String, long> end
            declare Output value: long end
        )";
        auto valid = rulesforge::compile_rfl_frontend(declarations + R"(
            rule "Paths" when
                $a: Item(detail.amount > 0 && rows[0].amount > 0 && scores["priority"] > 0)
                $b: Item(detail.amount > $a.rows[-1].amount)
                eval($a.detail.amount > $b.detail.amount - 1)
                $total: Number() from accumulate($p: Item(), sum($p.rows[0].amount))
            then
                insert Output {value = $a.scores["priority"] + $b.detail.amount}
            end
        )", "paths.rfl");
        if (!valid.ok && !valid.errors.empty())
            throw std::runtime_error(valid.errors[0].to_string());
        check(valid.ok);

        for (auto const* rule : {
            "rule \"Bad\" when Item(detail.missing > 0) then halt end",
            "rule \"Bad\" when Item(detail.amount.missing > 0) then halt end",
            "rule \"Bad\" when Item(rows[\"bad\"].amount > 0) then halt end",
            "rule \"Bad\" when Item(scores[0] > 0) then halt end",
            "rule \"Bad\" when $a: Item() Item(detail.amount > $a.detail.missing) then halt end",
            "rule \"Bad\" when $a: Item() Item(detail.amount > $a.detail.missing + 1) then halt end",
            "rule \"Bad\" when $a: Item() eval($a.detail.missing > 0) then halt end",
            "rule \"Bad\" when Number() from accumulate($a: Item(), sum($a.rows[0].missing)) then halt end",
            "rule \"Bad\" when $a: Item() then insert Output {value = $a.detail.missing} end",
            "rule \"Bad\" when $a: Item() then insert Output {value = $a.detail.missing + 1} end"
        }) {
            auto invalid = rulesforge::compile_rfl_frontend(declarations + rule, "paths.rfl");
            if (invalid.ok)
                throw std::runtime_error(std::string("Admitted invalid field path: ") + rule);
            check(!invalid.errors.empty());
            if (!invalid.errors.empty() &&
                invalid.errors[0].message.find("not found on fact type") == std::string::npos &&
                invalid.errors[0].message.find("not found on type") == std::string::npos)
                throw std::runtime_error(std::string(rule) + ": " + invalid.errors[0].to_string());
        }
    }

    it("compares nested and indexed OR bindings by their resolved leaf types") {
        const std::string declarations = R"(
            declare First amount: long end
            declare Second price: long text: String end
            declare A detail: First end
            declare B rows: List<Second> end
        )";
        auto valid = rulesforge::compile_rfl_frontend(declarations +
            "rule \"Common\" when A($v: detail.amount) or B($v: rows[0].price) then halt end",
            "paths.rfl");
        if (!valid.ok && !valid.errors.empty())
            throw std::runtime_error(valid.errors[0].to_string());
        check(valid.ok);
        auto invalid = rulesforge::compile_rfl_frontend(declarations +
            "rule \"Mismatch\" when A($v: detail.amount) or B($v: rows[0].text) then halt end",
            "paths.rfl");
        check(!invalid.ok);
        check(!invalid.errors.empty());
        if (!invalid.errors.empty())
            check(invalid.errors[0].message.find("incompatible binding '$v'") != std::string::npos);
    }

    it("recognizes keywords at EOF without splitting keyword-prefixed identifiers") {
        for (auto const* word : {"end", "then", "true", "containsKey"}) {
            auto exact = rulesforge::tokenize_rfl_frontend(word, "eof.rfl");
            auto followed = rulesforge::tokenize_rfl_frontend(std::string(word) + "\n", "eof.rfl");
            check(exact.size() == 1u);
            check(followed.size() == 1u);
            if (exact.size() != 1u || followed.size() != 1u) return;
            check(exact[0].kind == followed[0].kind);
            check(exact[0].kind != "IDENTIFIER");
            check(exact[0].text == word);
            auto prefix = rulesforge::tokenize_rfl_frontend(std::string(word) + "_suffix", "eof.rfl");
            check(prefix.size() == 1u);
            if (prefix.size() != 1u) return;
            check(prefix[0].kind == "IDENTIFIER");
        }
        auto valid = rulesforge::compile_rfl_frontend(
            "rule \"EndAtEOF\" when then halt end", "eof.rfl");
        if (!valid.ok && !valid.errors.empty())
            throw std::runtime_error(valid.errors[0].to_string());
        check(valid.ok);
    }

    it("requires compatible common binding kinds and declared types in OR branches") {
        const std::string declarations =
            "declare A value: long text: String end\n"
            "declare B value: long text: String end\n";
        for (auto const* condition : {
                "$x: A() or $x: B()",
                "$x: A() or B($x: value)",
                "A($x: value) or B($x: text)"}) {
            auto result = rulesforge::compile_rfl_frontend(
                declarations + "rule \"BadScope\" when " + condition + " then halt end\n",
                "bindings.rfl");
            check(!result.ok);
            check(!result.errors.empty());
            if (!result.errors.empty())
                check(result.errors[0].message.find("incompatible binding '$x'") != std::string::npos);
        }

        auto valid = rulesforge::compile_rfl_frontend(declarations +
            "rule \"CommonValue\" when A($x: value) or B($x: value) then halt end\n",
            "bindings.rfl");
        check(valid.ok);
        check(valid.errors.empty());
    }

    it("rejects mutations through inline fields and aggregate result bindings") {
        const std::string declarations = "declare A value: long end\n";
        for (auto const* rule : {
                "rule \"Bad\" when A($x: value) then retract $x end",
                "rule \"Bad\" when A($x: value) then update $x {value = 1} end",
                "rule \"Bad\" when $x: Number() from accumulate(A(), count()) then retract $x end"}) {
            for (auto const* suffix : {"", "\n"}) {
                auto result = rulesforge::compile_rfl_frontend(declarations + rule + suffix, "readonly.rfl");
                check(!result.ok);
                check(!result.errors.empty());
                if (result.errors.empty())
                    throw std::runtime_error(std::string("Expected read-only binding error for: ") + rule);
                if (result.errors[0].message.find("mutation requires a fact binding") == std::string::npos)
                    throw std::runtime_error(std::string(rule) + ": " + result.errors[0].to_string());
            }
        }
    }

    it("validates aggregate argument IR in the source and enclosing lexical scopes") {
        auto valid = rulesforge::compile_rfl_frontend(R"(
            declare Threshold minimum: long end
            declare Input value: long end
            rule "Aggregate" when
                $t: Threshold()
                $a: Number() from accumulate($p: Input($v: value), sum(max($p.value, $v) + $t.minimum))
                $b: Number() from accumulate(Input(), sum(value))
                $c: Number() from accumulate(Input(), sum(1+2*3))
                $d: Number() from accumulate(Input(), count())
            then halt end
        )", "aggregate.rfl");
        check(valid.ok);
        check(valid.errors.empty());

        for (auto const* argument : {"$missing.value", "$p.missing", "missing+1",
                                     "$p.value +", "unknownfunc(1)", "1, 2"}) {
            auto source = std::string("declare Input value: long end\n")
                + "rule \"Bad\" when Number() from accumulate($p: Input(), sum("
                + argument + ")) then halt end\n";
            auto invalid = rulesforge::compile_rfl_frontend(source, "aggregate.rfl");
            check(!invalid.ok);
            check(!invalid.errors.empty());
        }
    }

    it("rejects invalid comparison expressions and unknown computed bindings") {
        for (auto const* operand : {"1 +", "1 % 2", "unknownfunc(1)", "$absent.value-1",
                                    "$absent-1", "$value.missing-1"}) {
            std::string source =
                "declare Item value: long end\n"
                "rule \"Check\" when $i: Item(value > " + std::string(operand) +
                ")\nthen halt end\n";
            auto result = rulesforge::compile_rfl_frontend(source, "constraint.rfl");
            check(!result.ok);
            check(!result.errors.empty());
        }
        auto result = rulesforge::compile_rfl_frontend(R"(
            declare Item name: String end
            rule "Literal" when Item(name == "$unbound") then halt end
        )", "literal.rfl");
        check(result.ok);

        auto candidate = rulesforge::compile_rfl_frontend(R"(
            declare Customer limit: double end
            declare Item value: double base: double end
            rule "CurrentField" when Item(value > $base*1.2) then halt end
            rule "Correlated" when $c: Customer()
                Item(value > $c.limit*$base)
            then halt end
        )", "candidate.rfl");
        check(candidate.ok);
        check(candidate.errors.empty());
    }

    it("validates Eval IR and native arguments without scanning quoted binding names") {
        auto result = rulesforge::compile_rfl_frontend(R"(
            declare Item value: long end
            rule "Check" when $i: Item()
                eval($i.value-1 == 41 && "$literal" == "$literal")
                eval(native.inspect($i.value, "$other", $i.value + 1))
            then halt end
        )", "eval.rfl");
        check(result.ok);
        check(result.errors.empty());
    }

    it("reports invalid Eval bodies and undeclared bindings at their source location") {
        for (auto const* body : {"", "1 +", "$unknown.value > 0",
                                "native.inspect($unknown.value + 1)", "native.inspect(1,)"}) {
            std::string source =
                "declare Item value: long end\n"
                "rule \"Check\" when $i: Item()\n"
                "    eval(" + std::string(body) + ")\n"
                "then halt end\n";
            auto result = rulesforge::compile_rfl_frontend(source, "invalid-eval.rfl");
            check(!result.ok);
            check(!result.errors.empty());
            if (!result.errors.empty()) {
                check(result.errors[0].file_name == "invalid-eval.rfl");
                check(result.errors[0].line == 3u);
                check(result.errors[0].column >= 5u);
            }
        }
    }

    it("compiles valid single-file RFL and serializes symbols") {
        std::string const rfl = R"(
package com.shop


declare Order
    id: int
    total: double
    tier: String
end

rule "VipTiering"
salience 10
agenda-group "pricing"
no-loop
when
    $o: Order(total >= 1000.0)
then
    update $o { tier = "VIP" }
end

query VipOrders() returns ($o: Order)
    $o: Order(tier == "VIP")
end
)";

        auto result = rulesforge::compile_rfl_frontend(rfl, "pricing.rfl");
        check(result.ok);
        check(result.errors.empty());
        check(result.package_name == "com.shop");
        check(result.state.parsed_declarations.size() == 1);
        check(result.state.parsed_rules.size() == 1);
        check(result.state.parsed_queries.size() == 1);

        std::string const json = rulesforge::serialize_frontend_result_json(result);
        check(json.find("\"ok\":true") != std::string::npos);
        check(json.find("\"package\":\"com.shop\"") != std::string::npos);
        check(json.find("\"name\":\"VipTiering\"") != std::string::npos);
        check(json.find("\"agenda_group\":\"pricing\"") != std::string::npos);
        check(json.find("\"name\":\"VipOrders\"") != std::string::npos);
    }

    it("reports syntax, semantic, regex, and scalar expression errors with positions") {
        // Syntax error
        {
            auto res = rulesforge::compile_rfl_frontend("rule \"Broken\"\nwhen\n    $o: Order(\nend\n",
                                                        "broken.rfl");
            check(!res.ok);
            check(!res.errors.empty());
            check(res.errors[0].file_name == "broken.rfl");
            check(res.errors[0].line > 0);
        }

        // Semantic error (unknown field)
        {
            std::string const rfl = R"(
declare Order
    total: double
end
rule "BadField"
when
    $o: Order(nonexistent > 10)
then
    halt
end
)";
            auto res = rulesforge::compile_rfl_frontend(rfl, "semantic.rfl");
            check(!res.ok);
            check(!res.errors.empty());
        }

        // Invalid regex in matches constraint
        {
            std::string const rfl = R"(
declare Order
    code: String
end
rule "BadRegex"
when
    $o: Order(code matches "[unclosed")
then
    halt
end
)";
            auto res = rulesforge::compile_rfl_frontend(rfl, "regex.rfl");
            check(!res.ok);
            check(!res.errors.empty());
            check(res.errors[0].message.find("regular expression") != std::string::npos);
        }
    }

    it("imports DataBind .schema from memory and validates fields, enums, and conflicts") {
        rulesforge::VirtualWorkspace ws;
        ws.schemas["schemas/order.schema"] = kOrderSchema;

        // Valid relative schema import from subdirectory RFL
        {
            std::string const rfl = R"(
package com.shop
import schema "../schemas/order.schema"

declare Alert
    message: String
end

rule "HighValuePaid"
when
    $o: Order(total > 500.0 && status == OrderStatus.PAID)
then
    insert Alert { message = "vip" }
end
)";
            auto res = rulesforge::compile_rfl_frontend(rfl, "rules/main.rfl", ws);
            check(res.ok);
            check(res.errors.empty());

            std::string const json = rulesforge::serialize_frontend_result_json(res);
            check(json.find("\"from_schema\":true") != std::string::npos);
            check(json.find("\"name\":\"OrderStatus\"") != std::string::npos);
            check_contains(json.c_str(), "\"underlying_type\":\"uint8\"");
            check(res.state.parsed_enums.size() == 1u);
            if (res.state.parsed_enums.size() == 1u) {
                auto const& en = res.state.parsed_enums.front();
                check(en.enum_name == "OrderStatus");
                check_equal(en.underlying_type, std::string("uint8"));
                check(en.values.size() == 3u);
                if (en.values.size() == 3u) {
                    check(en.values[1].name == "PAID");
                    check(en.values[1].value == EnumNumericValue{int64_t{7}});
                    check(en.values[2].name == "SHIPPED");
                    check(en.values[2].value == EnumNumericValue{int64_t{42}});
                }
            }
        }

        // Unknown field on schema type fails semantic analysis
        {
            std::string const rfl = R"(
import schema "schemas/order.schema"
rule "BadSchemaField"
when
    $o: Order(missing_field == 1)
then
    halt
end
)";
            auto res = rulesforge::compile_rfl_frontend(rfl, "main.rfl", ws);
            check(!res.ok);
            check(!res.errors.empty());
        }

        // Internal declare colliding with imported schema short type name fails
        {
            std::string const rfl = R"(
import schema "schemas/order.schema"
declare Order
    x: int
end
)";
            auto res = rulesforge::compile_rfl_frontend(rfl, "conflict.rfl", ws);
            check(!res.ok);
            check(!res.errors.empty());
            check(res.errors[0].message.find("conflicts with DataBind schema type") !=
                  std::string::npos);
        }

        // Missing schema fails fast
        {
            std::string const rfl = "import schema \"missing.schema\"\n";
            auto res = rulesforge::compile_rfl_frontend(rfl, "missing.rfl", ws);
            check(!res.ok);
            check(!res.errors.empty());
            check(res.errors[0].message.find("Could not resolve DataBind schema import") !=
                  std::string::npos);
        }

        // Broken schema syntax reports schema file & error
        {
            rulesforge::VirtualWorkspace broken_ws;
            broken_ws.schemas["bad.schema"] = "schema Broken [invalid syntax";
            std::string const rfl = "import schema \"bad.schema\"\n";
            auto res = rulesforge::compile_rfl_frontend(rfl, "main.rfl", broken_ws);
            check(!res.ok);
            check(!res.errors.empty());
            check(res.errors[0].file_name == "bad.schema");
        }
    }

    it("resolves virtual multi-file exact and wildcard imports") {
        rulesforge::VirtualWorkspace ws;
        ws.rfl_files["common/types.rfl"] = R"(
declare Customer
    id: int
    vip: boolean
end
)";
        ws.rfl_files["common/alerts.rfl"] = R"(
declare AuditEvent
    reason: String
end
)";

        std::string const rfl = R"(
package app
import common.*

rule "VipAudit"
when
    $c: Customer(vip == true)
then
    insert AuditEvent { reason = "vip" }
end
)";
        auto res = rulesforge::compile_rfl_frontend(rfl, "main.rfl", ws);
        check(res.ok);
        check(res.errors.empty());
        check(res.state.parsed_declarations.size() == 2);

        // Missing virtual import fails fast
        auto missing = rulesforge::compile_rfl_frontend("import missing.types\n", "main.rfl", ws);
        check(!missing.ok);
        check(!missing.errors.empty());
        check(missing.errors[0].message.find("Could not resolve import") != std::string::npos);
    }

    it("resolves enum field types in the declaring file's import scope") {
        rulesforge::VirtualWorkspace ws;
        ws.rfl_files["catalog/Status.rfl"] = "package catalog\nenum Status Pending, Paid end\n";
        ws.rfl_files["archive/Status.rfl"] = "package archive\nenum Status Pending, Paid end\n";
        ws.rfl_files["sales/Order.rfl"] =
            "package sales\nimport catalog.Status\ndeclare Order state: Status end\n";

        std::string const imports = "import sales.Order\nimport archive.Status\n";
        auto valid = rulesforge::compile_rfl_frontend(imports +
            "rule \"Paid\" when Order(state == catalog.Status.Paid) then halt end\n",
            "main.rfl", ws);
        check(valid.ok);

        auto wrong_type = rulesforge::compile_rfl_frontend(imports +
            "rule \"WrongType\" when Order(state == Status.Paid) then halt end\n",
            "main.rfl", ws);
        check(!wrong_type.ok);
        check_equal(wrong_type.errors.size(), 1u);
        check_contains(wrong_type.errors.front().message.c_str(), "incompatible operand types");

        auto ambiguous = rulesforge::compile_rfl_frontend(
            "import sales.Order\nimport catalog.*\nimport archive.*\n"
            "rule \"Ambiguous\" when Order(state == Status.Paid) then halt end\n",
            "main.rfl", ws);
        check(!ambiguous.ok);
        check_equal(ambiguous.errors.size(), 1u);
        check_contains(ambiguous.errors.front().message.c_str(), "Unknown or ambiguous enum type");
    }

    it("compiles decision table CSV to RFL and validates with virtual declarations") {
        std::string const csv =
            "PACKAGE,com.example.dt\n"
            "DECLARE,Customer,\"name: String, balance: double\"\n"
            "DECLARE,Offer,\"message: String\"\n"
            ",CONDITION: Customer(balance > $1),\"ACTION: insert Offer { message = \"\"$1\"\" }\"\n"
            "High Balance Offer,5000,Approved\n";

        auto res = rulesforge::compile_decision_table_frontend(csv, "offers.csv");
        check(res.ok);
        check(res.errors.empty());
        check(!res.generated_rfl.empty());
        check(res.state.parsed_rules.size() == 1);
        check(res.state.parsed_rules[0].name == "High Balance Offer");

        std::string const json = rulesforge::serialize_frontend_result_json(res);
        check(json.find("\"generated_rfl\":") != std::string::npos);
    }

    it("tokenizes RHS with the same lexical tokens and source positions") {
        std::string const rfl =
            "rule \"R1\"\nwhen\n    $o: Order(total > 10)\nthen\n    halt\nend\n";
        auto tokens = rulesforge::tokenize_rfl_frontend(rfl, "tok.rfl");
        check(!tokens.empty());
        check(tokens[0].kind == "RULE");
        bool saw_halt = false;
        for (auto const& tok : tokens) {
            if (tok.kind == "IDENTIFIER" && tok.text == "halt") {
                check(tok.line == 5u);
                check(tok.column == 5u);
                saw_halt = true;
            }
        }
        check(saw_halt);

        std::string const json = rulesforge::serialize_tokens_json(tokens);
        check(json.starts_with("{\"tokens\":["));
        check(json.find("\"kind\":\"RULE\"") != std::string::npos);
    }
}
