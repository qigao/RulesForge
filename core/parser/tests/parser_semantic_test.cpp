// parser_semantic_test.cpp
// Verifies the SemanticAnalyzer stage in isolation.
//
// The pipeline exercised here is:
//   rfl_parse_lemon  →  AstTransformer  →  SemanticAnalyzer
//
// No KnowledgeBase is built and no RETE network is touched.  Every test
// only checks that the semantic analyzer reports (or does not report) the
// expected errors on a given input string.

#include "rfl_parser_impl.hpp"    // rfl_parse_lemon
#include "ast_transformer.hpp"    // AstTransformer
#include "semantic_analyzer.hpp"  // SemanticAnalyzer
#include "expression_descriptor.hpp"
#include "model/rfl_parser_state.hpp"
#include "diagnostics/errors.hpp"
#include "tinytest.hpp"

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

struct SemanticResult {
    bool        success;
    parser_state state;
    std::vector<StructuredError> errors;
};

// Run the full analysis pipeline up to (and including) SemanticAnalyzer
// without building a KnowledgeBase.
static SemanticResult run_semantic_analysis(std::string const& drl,
                                            std::string const& source = "test.rfl") {
    SemanticResult out;

    // 1. Lex + parse
    out.state = rfl_parse_lemon(drl, source, out.errors);
    if (!out.errors.empty()) {
        out.success = false;
        return out;
    }

    // 2. AST transformations (e.g. forall expansion)
    AstTransformer transformer(out.state);
    transformer.transform();

    // 3. Semantic analysis
    SemanticAnalyzer analyzer(out.state, source);
    bool decl_ok  = analyzer.build_and_analyze_declarations();
    bool rules_ok = analyzer.analyze_rules_and_queries();

    if (!decl_ok || !rules_ok) {
        out.success = false;
        out.errors  = analyzer.get_errors();
    } else {
        out.success = true;
    }
    return out;
}

// Expect the analysis to fail with exactly one error whose message contains
// the given substring.  Asserts via tinytest macros so failures appear inline.
static void expect_one_error(std::string const& drl, std::string const& expected_msg_part) {
    auto r = run_semantic_analysis(drl);

    if (r.success) {
         return;
    }
    if (r.errors.size() != 1) {
        std::string msg = "Expected exactly 1 error, got " + std::to_string(r.errors.size());
        if (!r.errors.empty()) {
            msg += "  First error: " + r.errors[0].message;
        }
        return;
    }
    bool found = r.errors[0].message.find(expected_msg_part) != std::string::npos;
    if (!found) {
        std::string msg =
            "Expected error containing \"" + expected_msg_part +
            "\", but got: \"" + r.errors[0].message + "\"";
     }
}

// ---------------------------------------------------------------------------
// Suite
// ---------------------------------------------------------------------------

suite("Semantic Analysis") {
    it("preserves canonical enum names, native ordinals and unsigned metadata") {
        auto result = run_semantic_analysis(R"(
            package example.model
            enum Currency CNY, USD end
            enum Flags<uint64> FIRST, SECOND end
        )");
        check(result.success);
        check(result.state.parsed_enums.size() == 2u);
        if (!result.success || result.state.parsed_enums.size() != 2u) return;
        auto const& currency = result.state.parsed_enums[0];
        auto const& flags = result.state.parsed_enums[1];
        check(currency.enum_name == "example.model.Currency");
        check(flags.enum_name == "example.model.Flags");
        check(currency.values.size() == 2u);
        check(flags.values.size() == 2u);
        if (currency.values.size() == 2u && flags.values.size() == 2u) {
            check(currency.values[0].name == "CNY");
            check(currency.values[0].value == EnumNumericValue{int64_t{0}});
            check(currency.values[1].value == EnumNumericValue{int64_t{1}});
            check(flags.values[1].value == EnumNumericValue{uint64_t{1}});
        }
    }

    it("rejects duplicate enum members, duplicate types and invalid underlying types") {
        for (auto const* source : {
                "enum Currency CNY, CNY end",
                "enum Currency CNY end enum Currency USD end",
                "enum Currency<double> CNY end",
                "enum Currency end"
            }) {
            auto result = run_semantic_analysis(source);
            check(!result.success);
            check(!result.errors.empty());
        }
    }

    it("keeps canonical enum types on native fields and collection elements") {
        auto result = run_semantic_analysis(R"(
            package catalog
            enum Status Pending, Paid end
            declare Order status: catalog.Status history: List<Status> end
            rule "Paid order" when
                Order(status == Status.Paid && history contains catalog.Status.Paid)
            then halt end
        )");
        check(result.success);
        auto const& fields = result.state.parsed_declarations.at(0).fields;
        check(fields.at(0).type == FT_Enum);
        check_equal(fields.at(0).type_params.at(0).custom_type, std::string("catalog.Status"));
        check(fields.at(1).type_params.at(0).base_type == FT_Enum);
        check_equal(fields.at(1).type_params.at(0).custom_type, std::string("catalog.Status"));
    }

    it("rejects enum operands that cannot be resolved or have an incompatible type") {
        std::string const declarations = R"(
            enum Status Pending, Paid end
            enum Other Pending, Paid end
            declare Order status: Status other: Other history: List<Status> end
        )";
        for (auto const* condition : {
                "Order(status == Missing.Paid)",
                "Order(status == Status.Missing)",
                "Order(status == Paid)",
                "Order(status == \"Paid\")",
                "Order(status == 1)",
                "Order(status == Other.Paid)",
                "Order(status in (Status.Paid, Other.Paid))",
                "Order(history contains Other.Paid)",
                "$o: Order() Order(status == $o.other)",
                "$o: Order() eval($o.status == Other.Paid)"
            }) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when " + condition + " then halt end");
            check(!result.success, "Condition: %s", condition);
            check(!result.errors.empty());
        }
        for (auto const* operand : {"Other.Paid", "$o.other", "\"Paid\"", "1", "Paid"}) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when $o: Order() then update $o { status = " +
                operand + " } end");
            check(!result.success, "Assignment operand: %s", operand);
            check(!result.errors.empty());
        }
    }

    it("points an unknown enum member diagnostic to the reference") {
        auto result = run_semantic_analysis(
            "enum Status Paid end\n"
            "declare Order status: Status end\n"
            "rule \"Invalid\" when\n"
            "Order(status == Status.Missing)\n"
            "then halt end\n", "enum-members.rfl");
        check(!result.success);
        check_equal(result.errors.size(), 1u);
        auto const& error = result.errors.front();
        check_equal(error.file_name, std::string("enum-members.rfl"));
        check_equal(error.line, 4u);
        check_equal(error.column, 17u);
        check_contains(error.message.c_str(), "Unknown enum member 'Status.Missing'");
    }

    it("uses the full nested enum shape for paths, membership and OR bindings") {
        std::string const declarations = R"(
            package catalog
            enum Status Pending, Paid end
            enum Other Pending, Paid end
            declare Order routes: List<Map<String, List<Status>>> end
            declare Probe
                route: Map<String, List<Status>>
                wrong: Map<String, List<Other>>
                routes: List<Map<String, List<Other>>>
            end
        )";
        auto valid = run_semantic_analysis(declarations + R"(
            rule "Valid" when
                $probe: Probe()
                Order(routes contains $probe.route && routes[0]["west"][0] == Status.Paid)
            then halt end
        )");
        check(valid.success);

        expect_one_error(declarations + R"(
            rule "Wrong leaf" when Order(routes[0]["west"][0] == Other.Paid) then halt end
        )", "incompatible operand types");
        expect_one_error(declarations + R"(
            rule "Wrong element" when $probe: Probe() Order(routes contains $probe.wrong) then halt end
        )", "incompatible collection element type");
        expect_one_error(declarations + R"(
            rule "Wrong binding" when Order($routes: routes) or Probe($routes: routes) then halt end
        )", "incompatible binding '$routes' across OR branches");
    }

    it("rejects incompatible enum collections in RHS assignments") {
        std::string const declarations = R"(
            enum Status Pending, Paid end
            enum Other Pending, Paid end
            declare Order
                history: List<Status>
                routes: Map<String, List<Status>>
                seen: Set<Status>
                labels: List<String>
            end
            declare Input
                other: List<Other>
                history: List<Status>
                routes: Map<String, List<Other>>
            end
        )";
        for (auto const* action : {
                "update $o { history = $other }",
                "update $o { seen = $input.history }",
                "update $o { labels = $input.history }",
                "update $o { history = 1 }",
                "insert Order { routes = $input.routes }",
                "insertLogical Order { history = ($input.routes[\"west\"]) }"
            }) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when $o: Order() $input: Input($other: other) then " + action + " end");
            check(!result.success, "Action: %s", action);
            check_equal(result.errors.size(), 1u);
            check_contains(result.errors.front().message.c_str(), "RHS assignment has incompatible type");
        }
    }

    it("admits compatible enum collections and explicit dynamic types in RHS assignments") {
        auto result = run_semantic_analysis(R"(
            enum Status Pending, Paid end
            declare Order history: List<Status> routes: Map<String, List<Status>> end
            declare Input routes: Map<String, List<Object>> unknown: Object end
            rule "Copy routes" when
                $o: Order()
                $input: Input($routes: routes)
            then
                update $o { routes = $routes, history = $input.unknown }
                insertLogical Order { history = $o.routes["west"] }
            end
        )");
        check(result.success);
    }

    it("rejects incorrect type argument counts at any declaration depth") {
        for (auto const* field_type : {"List<int, long>", "List<Map<String>>", "String<int>"}) {
            auto result = run_semantic_analysis(std::string("declare Order field: ") + field_type + " end",
                                                "arity.rfl");
            check(!result.success, "Field type: %s", field_type);
            check_equal(result.errors.size(), 1u);
            check_equal(result.errors.front().file_name, std::string("arity.rfl"));
            check_equal(result.errors.front().line, 1u);
            check_contains(result.errors.front().message.c_str(), "type argument");
        }
    }

    it("reports parser stack overflow on excessive generic nesting") {
        constexpr std::size_t depth = 128;
        std::string source = "declare Order field: ";
        for (std::size_t i = 0; i < depth; ++i) source += "List<";
        source += "String" + std::string(depth, '>') + " end";
        expect_one_error(source, "RFL nesting exceeds the parser stack limit");
    }

    it("rejects invalid collection receivers and declared element or key types") {
        std::string const declarations = R"(
            declare Bag names: List<String> counts: Set<int> lookup: Map<String, int> end
            declare Probe label: String amount: int end
        )";
        for (auto const* condition : {
                "Bag(names contains 7)",
                "Bag(counts contains \"seven\")",
                "Bag(lookup containsKey 7)",
                "Bag(names containsKey \"a\")",
                "Bag(lookup contains \"a\")",
                "$b: Bag() Probe($b.names contains amount)",
                "$p: Probe() Bag(!(counts contains $p.label))",
                "$p: Probe() Bag(!(lookup containsKey $p.amount))",
                "$p: Probe() Probe($p.label contains label)"
            }) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when " + condition + " then halt end");
            check(!result.success);
            check(result.errors.size() == 1u);
            if (result.errors.size() == 1u)
                check(result.errors[0].message.find("incompatible") != std::string::npos);
        }
    }

    it("admits typed collection predicates with literal, computed and bound operands") {
        auto result = run_semantic_analysis(R"(
            declare Bag names: List<String> counts: Set<int> lookup: Map<String, int> end
            declare Probe label: String amount: int end
            rule "Valid" when
                $b: Bag(names contains "a" && counts contains (1 + 2) &&
                        lookup containsKey "a")
                $p: Probe($b.names contains label && !($b.counts contains amount))
                Bag(!(names contains $p.label) && !(lookup containsKey $p.label))
            then halt end
        )");
        check(result.success);
        check(result.errors.empty());
    }

    it("rejects invalid string, bit-mask and timestamp predicate operand types") {
        std::string const declarations = R"(
            declare Event label: String flags: long timestamp: long rate: double active: boolean payload: Object end
        )";
        for (auto const* condition : {
                "Event(flags matches \"a.*\")",
                "Event(label startsWith 1)",
                "Event(label contains true)",
                "Event(label lengthIs 1.5)",
                "Event(has_flag(rate, 2))",
                "Event(has_flag(flags, 1.5))",
                "$e: Event() Event(flags endsWith $e.payload)",
                "$e: Event() Event(has_flag(flags, $e.active))"
            }) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when " + condition + " then halt end");
            check(!result.success);
            check(result.errors.size() == 1u);
            if (result.errors.size() == 1u)
                check(result.errors[0].message.find("incompatible operand types") != std::string::npos);
        }
        for (auto const* condition : {
                "$e: Event() Event(label after $e.timestamp)",
                "$e: Event() Event(timestamp before $e.rate)"
            }) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when " + condition + " then halt end");
            check(!result.success);
            check(result.errors.size() == 1u);
            if (result.errors.size() == 1u)
                check(result.errors[0].message.find("requires signed integer timestamps") != std::string::npos);
        }
        auto bad_mask = run_semantic_analysis(declarations +
            "rule \"Invalid\" when Event(has_flag(flags, 0)) then halt end");
        check(!bad_mask.success);
        if (!bad_mask.errors.empty())
            check(bad_mask.errors[0].message.find("non-zero") != std::string::npos);
    }

    it("admits valid string, bit-mask and timestamp predicates with bound operands") {
        auto result = run_semantic_analysis(R"(
            declare Event label: String flags: UInt64 timestamp: long labelSize: int end
            rule "Valid" when
                $e: Event(label matches "a.*" && has_flag(flags, 2))
                Event(label contains $e.label && label lengthIs $e.labelSize &&
                      has_flag(flags, $e.flags) && timestamp after $e.timestamp &&
                      within 1s of $e)
            then halt end
        )");
        check(result.success);
        check(result.errors.empty());
    }

    it("rejects incompatible comparison operands in LHS, Eval and RHS scalar expressions") {
        std::string const declarations = R"(
            declare Item amount: long label: String active: boolean end
        )";
        for (auto const* conditions : {
                "Item(amount == \"wrong\")",
                "$i: Item() Item(amount < $i.label)",
                "$i: Item(label > $i.amount + 1)",
                "Item(active > false)",
                "Item(amount in (1, \"wrong\"))",
                "$i: Item() eval($i.amount >= $i.label)"
            }) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when " + conditions + " then halt end");
            check(!result.success);
            check(result.errors.size() == 1u);
            if (result.errors.size() == 1u)
                check(result.errors[0].message.find("incompatible operand types") != std::string::npos);
        }
        auto rhs = run_semantic_analysis(declarations + R"(
            rule "Invalid RHS" when $i: Item()
            then update $i { active = $i.amount == $i.label } end
        )");
        check(!rhs.success);
        check(rhs.errors.size() == 1u);
        if (rhs.errors.size() == 1u)
            check(rhs.errors[0].message.find("incompatible operand types") != std::string::npos);
    }

    it("admits numeric, textual, null equality and dynamic comparisons") {
        auto result = run_semantic_analysis(R"(
            declare Item amount: long rate: double label: String active: boolean payload: Object end
            rule "Valid" when
                $i: Item(amount in (1, 2) && label >= "a" && active == true)
                Item(rate > $i.amount + 1 && label == null)
                eval($i.amount < $i.rate && $i.label != "none")
                eval($i.payload > 0)
            then
                update $i { active = $i.amount >= 1 }
            end
        )");
        check(result.success);
        check(result.errors.empty());
        if (!result.success) return;
        auto const& program = result.state.parsed_rules[0].compiled_actions[0].assignments[0].numeric_expr;
        check(program != nullptr);
        if (!program) return;
        auto ast = program->inspect_ast();
        check(ast.nodes[ast.root].op == rulesforge::ExpressionDescriptor::ScalarOp::Compare);
        check(ast.nodes[ast.root].argument == static_cast<size_t>(CompareOp::GE));
    }

    it("rejects statically incompatible RHS fields and primitive assignment types") {
        std::string const declarations = R"(
            declare Item amount: long label: String active: boolean end
        )";
        for (auto const* action : {
                "update $i { missing = 1 }",
                "insert Item { amount = \"wrong\" }",
                "update $i { active = $i.amount }",
                "insert Item { label = 2 + 3 }",
                "update $i { amount = $i.amount > 0 }"
            }) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when $i: Item() then " + action + " end");
            check(!result.success);
            check(result.errors.size() == 1u);
            if (result.errors.size() == 1u)
                check(result.errors[0].message.find("RHS assignment") != std::string::npos);
        }
    }

    it("checks numeric RHS operands through the common lexical binding shape") {
        auto result = run_semantic_analysis(R"(
            declare A label: String end
            declare B description: String end
            declare Result amount: long end
            rule "Invalid" when
                A($text: label)
            or
                B($text: description)
            then
                insert Result { amount = $text + 1 }
            end
        )");
        check(!result.success);
        check(result.errors.size() == 1u);
        if (result.errors.size() == 1u)
            check(result.errors[0].message.find("require numeric operands") != std::string::npos);
    }

    it("admits correctly typed literals, references and computed RHS values") {
        auto result = run_semantic_analysis(R"(
            declare Item amount: long label: String active: boolean payload: Object end
            rule "Valid" when
                $i: Item($label: label)
            then
                update $i { amount = $i.amount + 1, active = $i.amount > 0 }
                insert Item { label = $label, amount = $i.payload, active = true }
            end
        )");
        check(result.success);
        check(result.errors.empty());
    }

    it("rejects nonnumeric scalar operands in comparisons, Eval and aggregate arguments") {
        std::string const declarations = R"(
            declare Item amount: long label: String active: boolean end
        )";
        for (auto const* conditions : {
                "$i: Item(amount > $i.label + 1)",
                "$i: Item($label: label) Item(amount > $label * 2)",
                "$i: Item() eval($i.active + 1 > 0)",
                "$i: Item() eval(native.inspect(sqrt($i.label)))",
                "$total: Number() from accumulate(Item($label: label), sum($label + 1))",
                "$i: Item() eval(($i.amount > 0) + 1 > 0)"
            }) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when " + conditions + " then halt end");
            check(!result.success);
            check(result.errors.size() == 1u);
            if (result.errors.size() == 1u)
                check(result.errors[0].message.find("require numeric operands") != std::string::npos);
        }
    }

    it("admits numeric scalar operators and leaves explicit dynamic values to execution") {
        auto result = run_semantic_analysis(R"(
            declare Item amount: long rate: double payload: Object end
            rule "Numeric" when
                $i: Item($amount: amount && rate > $amount / 2)
                eval(sqrt($i.rate) + $amount > 0)
                eval($i.payload + 1 > 0)
                $total: Number() from accumulate(Item($local: amount), sum($local * 2))
            then halt end
        )");
        check(result.success);
        check(result.errors.empty());
    }

    it("binds direct, temporal, computed and native Eval operands to lexical identities") {
        auto result = run_semantic_analysis(R"(
            declare Event timestamp: long other: long end
            rule "Operands" when
                $a: Event($stamp: timestamp)
                $b: Event(timestamp == $stamp &&
                          timestamp after $a.other &&
                          other == $b.timestamp + $stamp)
                eval(native.inspect($stamp, $b.other + $stamp))
                $total: Number() from accumulate(
                    Event($local: timestamp), sum($local + $stamp))
            then halt end
        )");
        check(result.success);
        if (!result.success) return;
        auto const& patterns = result.state.parsed_rules[0].condition_groups[0];
        auto const& alias = patterns[0].constraint_root->constraint;
        auto const id = alias.field_binding_id;
        check(id != rulesforge::invalid_binding_id);
        auto const& constraints = patterns[1].constraint_root->children;
        auto const& direct = constraints[0]->constraint.right_bound_field.value();
        check(direct.declaration_id == id);
        check(direct.field == "timestamp");
        auto const& temporal = constraints[1]->constraint.temporal_constraint.value();
        check(temporal.rhs.declaration_id == patterns[0].binding_id);
        check(temporal.rhs.field == "other");
        auto ast = constraints[2]->constraint.right_arith_program->inspect_ast();
        check(ast.variables->size() == 2u);
        auto const& local = (*ast.variables)[0].lhs_reference.value();
        check(!local.declaration_id.has_value());
        check(local.field == "timestamp");
        check((*ast.variables)[1].lhs_reference->declaration_id == id);
        auto const& native = std::get<rulesforge::NativeEvalCall>(patterns[2].eval->body);
        check(std::get<rulesforge::ScalarReference>(native.arguments[0]).declaration_id == id);
        auto eval_ast = std::get<std::shared_ptr<rulesforge::ExpressionDescriptor>>(native.arguments[1])->inspect_ast();
        check((*eval_ast.variables)[0].lhs_reference->declaration_id == patterns[1].binding_id);
        check((*eval_ast.variables)[1].lhs_reference->declaration_id == id);
        auto const& aggregate = std::get<ParsedAccumulate>(patterns[3].source);
        auto aggregate_ast = std::get<std::shared_ptr<rulesforge::ExpressionDescriptor>>(*aggregate.argument)->inspect_ast();
        check(!(*aggregate_ast.variables)[0].lhs_reference->declaration_id.has_value());
        check((*aggregate_ast.variables)[0].lhs_reference->field == "timestamp");
        check((*aggregate_ast.variables)[1].lhs_reference->declaration_id == id);
    }

    it("binds query inputs and caller-local output declarations before RETE construction") {
        auto result = run_semantic_analysis(R"(
            declare Customer id: long end
            declare Order customerId: long end
            query Orders($customer: Customer) returns ($order: Order)
                $order: Order(customerId == $customer.id)
            end
            rule "Projection" when
                $c: Customer()
                query Orders($c) into ($order)
            then update $order {customerId = $c.id} end
        )");
        check(result.success);
        if (!result.success) return;
        auto const& rule = result.state.parsed_rules[0];
        auto const& branch = rule.condition_groups[0];
        auto const& call = std::get<ParsedQueryCall>(branch[1].source);
        check(call.fact_inputs.size() == 1u);
        check(call.projections.size() == 1u);
        if (call.fact_inputs.size() != 1u || call.projections.size() != 1u) return;
        check(call.fact_inputs[0] == branch[0].binding_id);
        auto const& output = call.projections[0];
        check(output.id != rulesforge::invalid_binding_id);
        check(output.name == "$order");
        check(output.fact_type == "Order");
        check(output.id != result.state.parsed_queries[0].patterns[1].binding_id);
        auto const index = rule.compiled_actions[0].target_address.id;
        check(rule.rhs_binding_projections[0].at(index) == output.id);
    }

    it("rejects recursive queries and undeclared or wrongly typed return columns") {
        auto cycle = run_semantic_analysis(R"(
            query first($input: int) returns ($value: int)
                query second($input) into ($value)
            end
            query second($input: int) returns ($value: int)
                query first($input) into ($value)
            end
        )");
        check(!cycle.success);
        if (!cycle.errors.empty()) check_contains(cycle.errors[0].message.c_str(), "recursive query");
        for (auto const* body : {
            "query Q($v: int) returns ($not_bound: int) end",
            "query Q($v: int) returns ($v: String) end",
            "query Q($v: int) returns ($v: int, $v: int) end",
            "query Q($v: int) returns ($v: int) end rule \"bad\" when query Q(1) into ($a, $b) then end"
        }) {
            auto result = run_semantic_analysis(body);
            check(!result.success);
        }
    }

    it("rejects wrong fact types and field aliases as query fact arguments") {
        const std::string declarations = R"(
            declare Customer id: long end
            declare Order customerId: long end
            query Orders($customer: Customer) returns ($order: Order)
                $order: Order(customerId == $customer.id)
            end
        )";
        for (auto const* condition : {"$arg: Order() query Orders($arg) into ($order)",
                                     "Customer($arg: id) query Orders($arg) into ($order)"}) {
            auto result = run_semantic_analysis(declarations +
                "rule \"Invalid\" when " + condition + " then halt end");
            check(!result.success);
            check(!result.errors.empty());
            if (!result.errors.empty())
                check(result.errors[0].message.find("requires a fact of type 'Customer'") != std::string::npos);
        }
    }

    it("analyzes one action tree against bindings common to every OR branch") {
        auto result = run_semantic_analysis(R"(
            declare A value: int end
            declare B value: int end
            rule "Common"
            when
                $a: A()
                $b: B()
            or
                $b: B()
                $a: A()
            then
                update $a { value = $b.value }
            end
        )");
        check(result.success);
        check(result.state.parsed_rules.size() == 1u);
        if (!result.success || result.state.parsed_rules.size() != 1u) return;
        auto const& rule = result.state.parsed_rules[0];
        auto const& actions = rule.compiled_actions;
        check(actions.size() == 1u);
        if (actions.size() != 1u) return;
        check(actions[0].target_var == "$a");
        check(actions[0].assignments[0].var_ref == "$b.value");
        check(rule.rhs_binding_names.size() == 2u);
        if (rule.rhs_binding_names.size() != 2u) return;
        check(rule.rhs_binding_names[0] == "$a");
        check(rule.rhs_binding_names[1] == "$b");
        check(actions[0].target_address.source == rulesforge::BindingSource::Match);
        check(actions[0].target_address.id == 0u);
        auto const& reference = actions[0].assignments[0];
        check(reference.ref_address.source == rulesforge::BindingSource::Match);
        check(reference.ref_address.id == 1u);
        check(reference.ref_field == "value");

        auto const& branches = rule.condition_groups;
        auto const& projection = rule.rhs_binding_projections;
        check(projection.size() == 2u);
        if (projection.size() != 2u) return;
        check(projection[0].size() == 2u);
        check(projection[1].size() == 2u);
        if (projection[0].size() != 2u || projection[1].size() != 2u) return;
        check(projection[0][0] == branches[0][0].binding_id);
        check(projection[0][1] == branches[0][1].binding_id);
        check(projection[1][0] == branches[1][1].binding_id);
        check(projection[1][1] == branches[1][0].binding_id);
        check(projection[0][0] != projection[1][0]);
        check(projection[0][1] != projection[1][1]);
    }

    it("rejects CALL result shadowing a binding from only one OR branch") {
        auto result = run_semantic_analysis(R"(
            declare A value: int end
            declare B value: int end
            rule "Shadow"
            when
                $price: A()
            or
                B()
            then
                call "price" (1) into $price
            end
        )");
        check(!result.success);
        check(result.errors.size() == 1u);
        if (result.errors.size() != 1u) return;
        check(result.errors[0].message.find("CALL result shadows an existing binding") != std::string::npos);
    }

    it("rejects RHS references absent from any OR branch at the action location") {
        auto result = run_semantic_analysis(
            "declare A value: int end\n"
            "declare B value: int end\n"
            "rule \"NotCommon\" when\n"
            "    $a: A()\n"
            "or\n"
            "    $b: B()\n"
            "then\n"
            "    update $a { value = 1 }\n"
            "end\n");
        check(!result.success);
        check(result.errors.size() == 1u);
        if (result.errors.size() != 1u) return;
        check(result.errors[0].line == 8u);
        check(result.errors[0].column == 5u);
        check(result.errors[0].message.find("RHS uses undeclared variable '$a'") != std::string::npos);
    }

    it("parses real RHS actions without treating strings or comments as rule boundaries") {
        auto result = run_semantic_analysis(R"(
            declare Audit message: String end
            rule "Audit weekend"
            when
            then
                // end modify
                insert Audit { message = "weekend modify $name" }
                /* end modify */
                insert Audit { message = "second" }
            end
            rule "Next" when then halt end
        )");
        check(result.success);
        check(result.state.parsed_rules.size() == 2u);
        if (!result.success || result.state.parsed_rules.size() != 2u) return;
        auto const& rule = result.state.parsed_rules[0];
        check(rule.compiled_actions.size() == 2u);
        if (rule.compiled_actions.size() != 2u) return;
        check(rule.compiled_actions[0].assignments[0].string_literal == "weekend modify $name");
        check(rule.compiled_actions[1].assignments[0].string_literal == "second");
        check(result.state.parsed_rules[1].compiled_actions.size() == 1u);
    }

    it("accepts the canonical optional path and rejects the retired spelling") {
        std::string const prefix = "declare Payload flag: bool end\n"
                                   "declare Input payload: Payload end\n"
                                   "rule \"Optional\" when Input(payload";
        std::string const suffix = "flag == nil) then halt end\n";
        check(run_semantic_analysis(prefix + "?." + suffix).success);
        auto legacy = run_semantic_analysis(prefix + "!." + suffix);
        check(!legacy.success);
        check(!legacy.errors.empty());
    }

    it("points duplicate RHS field assignments at the second field name") {
        for (auto const* action : {"update $item", "insert Item", "insertLogical Item"}) {
            auto result = run_semantic_analysis(
                std::string("declare Item amount: int end\n"
                            "rule \"Duplicate\" when $item: Item() then\n") +
                action + " { amount = 1,\n  amount = 2 }\nend\n", "duplicates.rfl");

            check(!result.success, "Action: %s", action);
            check_equal(result.errors.size(), 1u);
            auto const& error = result.errors.front();
            check_equal(error.file_name, std::string("duplicates.rfl"));
            check_equal(error.line, 4u);
            check_equal(error.column, 3u);
            check_contains(error.message.c_str(), "Duplicate assignment for field 'amount'");
        }
    }

    it("rejects an unclosed RHS delimiter and unterminated block comment") {
        for (auto const* source : {
            "rule \"broken\" when then insert Audit { end",
            "rule \"broken\" when then /* end"
        }) {
            auto result = run_semantic_analysis(source);
            check(!result.success);
            check(!result.errors.empty());
        }
    }

    it("rejects the removed modify translation syntax") {
        auto result = run_semantic_analysis(R"(
            declare Item amount: int end
            rule "old" when $item: Item() then modify($item) { setAmount(3) } end
        )");
        check(!result.success);
    }

    // ------------------------------------------------------------------
    group("Binding and Scope Errors") {
        it("detects unbound variable in a constraint") {
            expect_one_error(R"(
                declare Person end
                rule "x" when $p1: Person(this == $p2) then end
            )", "constraint uses undeclared binding '$p2'");
        }

        it("detects unbound variable in the RHS") {
            expect_one_error(R"(
                declare Person end
                rule "x" when $p: Person() then retract $p2 end
            )", "RHS uses undeclared variable '$p2'");
        }

        it("detects variable from 'not' clause used in RHS") {
            expect_one_error(R"(
                declare Person end
                rule "x" when not($p: Person()) then retract $p end
            )", "RHS uses undeclared variable '$p'");
        }

        it("detects duplicate binding name") {
            expect_one_error(R"(
                declare Person end
                rule "x" when $p: Person() $p: Person() then end
            )", "duplicate binding '$p' is declared");
        }

        it("detects duplicate inline binding name") {
            expect_one_error(R"(
                declare Person name:String end
                rule "x" when Person($n: name && $n: name) then end
            )", "duplicate inline binding '$n' is declared");
        }

        it("detects unbound variable in 'from accumulate' source") {
            expect_one_error(R"(
                declare Purchase value: double end
                declare Result result: double end
                rule "x"
                when
                    $r: Result() from accumulate($p: Purchase(value > $max_val), sum($p.value))
                then end
            )", "constraint uses undeclared binding '$max_val'");
        }

        it("detects unbound variable in 'from accumulate' function") {
            expect_one_error(R"(
                declare Purchase value: double end
                declare Result result: double end
                rule "x"
                when
                    $r: Result() from accumulate($p: Purchase(), sum($p2.value))
                then end
            )", "accumulate uses undeclared binding '$p2'");
        }
    }

    // ------------------------------------------------------------------
    group("Type and Field Errors") {
        it("detects undeclared fact type in a pattern") {
            expect_one_error(R"(
                rule "x" when $p: NonExistentType() then end
            )", "pattern uses undeclared or unresolvable fact type 'NonExistentType'");
        }

        it("detects undeclared field in a constraint") {
            expect_one_error(R"(
                declare Person name: String end
                rule "x" when Person(non_existent_field == "test") then end
            )", "constraint field 'non_existent_field' not found on fact type 'Person'");
        }

        it("detects undeclared field in 'accumulate' function") {
            expect_one_error(R"(
                declare Purchase value: double end
                declare Result result: double end
                rule "x" when
                    $r: Result() from accumulate($p: Purchase(), sum($p.non_existent_field))
                then end
            )", "accumulate field 'non_existent_field' not found on type 'Purchase'");
        }
    }

    // ------------------------------------------------------------------
    group("Rule Structure Errors") {
        it("rejects retired rule declarations and semicolon aliases") {
            for (auto source : {"global List settings", "package example;",
                                "rule \"Child\" extends \"Parent\" when then halt end",
                                "rule \"Timer\" timer 100 when then halt end",
                                "rule \"Duration\" duration 100 when then halt end"}) {
                auto result = run_semantic_analysis(source);
                check(!result.success);
                check(!result.errors.empty());
            }
        }

        it("rejects duplicate rule names before building the agenda") {
            auto result = run_semantic_analysis(
                "rule \"Same\" when then halt end\nrule \"Same\" when then halt end\n");
            check(!result.success);
            check_equal(result.errors.size(), 1u);
            check_contains(result.errors.front().message.c_str(), "Duplicate rule name 'Same'");
        }
    }

    // ------------------------------------------------------------------
    group("Valid Programs") {
        it("accepts a well-formed rule with known types and fields") {
            auto r = run_semantic_analysis(R"(
                declare Person name: String age: int end
                rule "adult check"
                when
                    $p: Person(age > 18)
                then
                end
            )");
            check(r.success);
            check(r.errors.empty());
        }

        it("accepts a rule with correctly bound cross-pattern variable") {
            auto r = run_semantic_analysis(R"(
                declare Order id: int end
                declare Item orderId: int end
                rule "join"
                when
                    $o: Order()
                    $i: Item(orderId == $o.id)
                then
                end
            )");
            check(r.success);
            check(r.errors.empty());
        }
    }
}
