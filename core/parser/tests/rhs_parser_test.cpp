#include "rhs_test_support.hpp"
#include "expression_descriptor.hpp"
#include "tinytest.hpp"
#include <limits>

using namespace rulesforge;

// Helper: standard LHS bindings for most tests
static std::map<std::string, int> make_bindings() {
    return {{"$user", 0}, {"$item", 1}, {"$order", 2}};
}

suite("RhsParser") {
    it("admits literal-first arithmetic and classifies values by the shared AST root") {
        std::string error;
        auto actions = rulesforge::test::parse_rhs(
            "insert Result { a = 1+2*3, b = 1 - 2, c = -2, d = 1.25e2, e = \"$name\" }",
            make_bindings(), &error);
        check_true(error.empty());
        check_equal(actions.size(), 1u);
        if (actions.size() != 1u) return;
        auto const& assignments = actions[0].assignments;
        check_equal(assignments.size(), 5u);
        if (assignments.size() != 5u) return;
        check(assignments[0].numeric_expr != nullptr);
        check(assignments[1].numeric_expr != nullptr);
        if (!assignments[0].numeric_expr || !assignments[1].numeric_expr) return;
        auto a = assignments[0].numeric_expr->evaluate(nullptr, nullptr);
        auto b = assignments[1].numeric_expr->evaluate(nullptr, nullptr);
        check_equal(std::get<int64_t>(*a), int64_t{7});
        check_equal(std::get<int64_t>(*b), int64_t{-1});
        check_equal(std::get<int64_t>(assignments[2].precomputed_literal), int64_t{-2});
        check_equal(std::get<double>(assignments[3].precomputed_literal), 125.0);
        check_equal(assignments[4].string_literal, std::string("$name"));
    }
    it("rejects unsupported operators and incomplete expression prefixes") {
        for (auto expression : {"1 % 2", "1 ^ 2", "1 ? 2 : 3", "1 2", "1 +"}) {
            std::string error;
            auto actions = rulesforge::test::parse_rhs(
                std::string("insert Result { value = ") + expression + " }", make_bindings(), &error);
            check(actions.empty());
            check(!error.empty());
        }
    }

    it("preserves decoded string bytes when compiling an expression condition") {
        std::string error;
        auto actions = rulesforge::test::parse_rhs(
            R"(if $user.name == "a\"b\\c\n" { halt })", make_bindings(), &error);
        check_true(error.empty());
        check_equal(actions.size(), size_t{1});
        auto result = actions.front().condition->evaluate(
            [](void*, ExpressionDescriptor::Variable const&) -> std::optional<ConstraintValue> {
                return std::string("a\"b\\c\n");
            }, nullptr);
        check_true(result.has_value());
        check_true(std::get<bool>(*result));
    }
    group("generated lexer and token ownership") {
        it("owns compiled names and escaped literals after the source is overwritten") {
            std::string source = R"(insert VeryLongRecordNameBeyondSmallStringStorage {
                update_count = 7, insertion_count = -3, name = "first\nsecond\t\"quoted\""
            })";
            std::string error;
            auto actions = rulesforge::test::parse_rhs(source, make_bindings(), &error);
            check_true(error.empty());
            check_equal(actions.size(), 1u);
            source.assign(4096, 'x');
            check_equal(actions[0].target_type,
                        std::string("VeryLongRecordNameBeyondSmallStringStorage"));
            check_equal(actions[0].assignments[0].field_name, std::string("update_count"));
            check_equal(std::get<int64_t>(actions[0].assignments[1].precomputed_literal), -3);
            check_equal(actions[0].assignments[2].string_literal,
                        std::string("first\nsecond\t\"quoted\""));
        }
        it("rejects unterminated strings unsupported escapes and embedded NUL input") {
            for (std::string const& source : std::vector<std::string>{R"(insert X { name = "unterminated })",
                                       R"(insert X { name = "bad\q" })",
                                       std::string("halt\0halt", 9)}) {
                std::string error;
                auto actions = rulesforge::test::parse_rhs(source, make_bindings(), &error);
                check_true(actions.empty());
                check_false(error.empty());
            }
        }
    }

    group("numeric literal admission") {
        it("preserves both int64 limits exactly") {
            std::string error;
            auto actions = rulesforge::test::parse_rhs(
                "update $user { low = -9223372036854775808, high = 9223372036854775807 }",
                make_bindings(), &error);
            check_true(error.empty());
            check_equal(actions.size(), 1u);
            check_equal(std::get<int64_t>(actions[0].assignments[0].precomputed_literal),
                        std::numeric_limits<int64_t>::min());
            check_equal(std::get<int64_t>(actions[0].assignments[1].precomputed_literal),
                        std::numeric_limits<int64_t>::max());
        }
        it("rejects integer overflow instead of compiling an approximate numeric expression") {
            for (auto literal : {"9223372036854775808", "-9223372036854775809"}) {
                std::string error;
                auto actions = rulesforge::test::parse_rhs(
                    std::string("update $user { value = ") + literal + " }", make_bindings(), &error);
                check_true(actions.empty());
                check_true(error.find("exceeds int64 range") != std::string::npos);
            }
        }
        it("rejects floating overflow without using a second evaluator") {
            std::string error;
            std::string literal(310, '9');
            auto actions = rulesforge::test::parse_rhs(
                "update $user { value = " + literal + ".0 }", make_bindings(), &error);
            check_true(actions.empty());
            check_true(error.find("exceeds double range") != std::string::npos);
        }
    }

    // ========================================================================
    // Basic Actions
    // ========================================================================

    group("update") {
        it("parses update with field assignments") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { name = "alice", age = 30 })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::UPDATE);
            check(actions[0].target_var == "$user");
            check(actions[0].assignments.size() == 2);
            check(actions[0].assignments[0].field_name == "name");
            check(actions[0].assignments[0].type == RhsValueType::STRING);
            check(actions[0].assignments[0].string_literal == "alice");
            check(actions[0].assignments[1].field_name == "age");
            check(actions[0].assignments[1].type == RhsValueType::NUMERIC);
        }

        it("parses update with empty braces") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user {})", make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::UPDATE);
            check(actions[0].assignments.empty());
        }

        it("allows trailing comma") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { x = 1, })", make_bindings());

            check(actions.size() == 1);
            check(actions[0].assignments.size() == 1);
        }

        it("fails on undeclared variable") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(update $unknown { x = 1 })", make_bindings(), &err);

            check(actions.empty());
            check(!err.empty());
        }
    }

    group("insert") {
        it("parses insert with type name and fields") {
            auto actions = rulesforge::test::parse_rhs(
                R"(insert Order { total = 100, status = "new" })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::INSERT);
            check(actions[0].target_type == "Order");
            check(actions[0].assignments.size() == 2);
        }
    }

    group("insertLogical") {
        it("parses insertLogical") {
            auto actions = rulesforge::test::parse_rhs(
                R"(insertLogical Discount { rate = 0.1 })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::INSERT_LOGICAL);
            check(actions[0].target_type == "Discount");
        }
    }

    group("retract") {
        it("parses retract with declared variable") {
            auto actions = rulesforge::test::parse_rhs(
                R"(retract $item)", make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::RETRACT);
            check(actions[0].target_var == "$item");
        }

        it("fails on undeclared variable") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(retract $unknown)", make_bindings(), &err);

            check(actions.empty());
            check(!err.empty());
        }
    }

    group("halt") {
        it("parses halt") {
            auto actions = rulesforge::test::parse_rhs(
                R"(halt)", make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::HALT);
        }
    }

    group("setFocus") {
        it("parses setFocus with string arg") {
            auto actions = rulesforge::test::parse_rhs(
                R"(setFocus("priority"))", make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::SET_FOCUS);
            check(actions[0].focus_group == "priority");
        }
    }

    // ========================================================================
    // Field Assignment Value Types
    // ========================================================================

    group("value types") {
        it("parses string literal") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { name = "bob" })", make_bindings());

            auto const& a = actions[0].assignments[0];
            check(a.type == RhsValueType::STRING);
            check(a.string_literal == "bob");
        }

        it("parses boolean true") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { active = true })", make_bindings());

            auto const& a = actions[0].assignments[0];
            check(a.type == RhsValueType::BOOLEAN);
            check(a.string_literal == "true");
            check(a.has_precomputed_literal);
            check(std::holds_alternative<bool>(a.precomputed_literal));
            check(std::get<bool>(a.precomputed_literal));
        }

        it("parses boolean false") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { active = false })", make_bindings());

            auto const& a = actions[0].assignments[0];
            check(a.type == RhsValueType::BOOLEAN);
            check(a.string_literal == "false");
            check(a.has_precomputed_literal);
            check(std::holds_alternative<bool>(a.precomputed_literal));
            check(!std::get<bool>(a.precomputed_literal));
        }

        it("parses variable reference") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { score = $item })", make_bindings());

            auto const& a = actions[0].assignments[0];
            check(a.type == RhsValueType::VAR_REF);
            check(a.var_ref == "$item");
        }

        it("parses variable field reference") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { score = $item.price })", make_bindings());

            auto const& a = actions[0].assignments[0];
            check(a.type == RhsValueType::VAR_REF);
            check(a.var_ref == "$item.price");
        }

        it("parses numeric expression") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { score = $item.price * 2 + 1 })",
                make_bindings());

            auto const& a = actions[0].assignments[0];
            check(a.type == RhsValueType::NUMERIC);
            check(a.numeric_expr != nullptr);
        }

        it("allows declared global in expression") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { score = $threshold + 1 })",
                make_bindings(),
                nullptr,
                std::unordered_set<std::string>{"$threshold"});

            check(actions.size() == 1);
            auto const& a = actions[0].assignments[0];
            check(a.type == RhsValueType::NUMERIC);
            check(a.numeric_expr != nullptr);
        }

        it("fails on undeclared expression variable") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { score = $missing + 1 })",
                make_bindings(),
                &err);

            check(actions.empty());
            check(err.find("RHS uses undeclared variable '$missing'") != std::string::npos);
        }

        it("fails on undeclared variable reference source") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { score = $missing.value })",
                make_bindings(),
                &err);

            check(actions.empty());
            check(err.find("RHS uses undeclared variable '$missing'") != std::string::npos);
        }

        it("compiles admitted scalar math functions") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user {
                    f = floor($item.price),
                    a = abs($item.price),
                    p = pow($item.price, 2),
                    s = sqrt(100)
                })", make_bindings());

            check(actions[0].assignments.size() == 4);
            for (auto const& a : actions[0].assignments) {
                check(a.type == RhsValueType::NUMERIC);
                check(a.numeric_expr != nullptr);
            }
        }

        it("rejects unsupported historical string functions during compilation") {
            for (auto source : {R"(update $user { name = concat("Mr. ", $user.name) })",
                                R"(update $user { tag = to_upper("vip") })"}) {
                std::string error;
                auto actions = rulesforge::test::parse_rhs(source, make_bindings(), &error);
                check_empty(actions);
                check_false(error.empty());
                check_contains(error.c_str(), "Unknown parse_scalar_function");
            }
        }

        it("parses complex nested functions") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { result = floor(abs(sin($item.price)) * 100) })",
                make_bindings());

            check(actions[0].assignments[0].type == RhsValueType::NUMERIC);
            check(actions[0].assignments[0].numeric_expr != nullptr);
        }
    }

    // ========================================================================
    // Control Flow
    // ========================================================================

    group("if") {
        it("parses if with then block") {
            auto actions = rulesforge::test::parse_rhs(
                R"(if $user.age > 18 { update $user { status = "adult" } })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::IF);
            check(actions[0].condition != nullptr);
            check(actions[0].then_actions.size() == 1);
            check(actions[0].else_actions.empty());
        }

        it("parses if/else") {
            auto actions = rulesforge::test::parse_rhs(
                R"(if $user.age > 18 { update $user { status = "adult" } }
                   else { update $user { status = "minor" } })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].then_actions.size() == 1);
            check(actions[0].else_actions.size() == 1);
        }

        it("parses else if chain") {
            auto actions = rulesforge::test::parse_rhs(
                R"(if $user.age > 60 { halt }
                   else if $user.age > 18 { halt }
                   else { halt })",
                make_bindings());

            check(actions.size() == 1);
            // else branch contains a nested IF
            check(actions[0].else_actions.size() == 1);
            check(actions[0].else_actions[0].type == RhsActionType::IF);
            check(actions[0].else_actions[0].else_actions.size() == 1);
        }
    }

    group("for") {
        it("parses for with variable iteration") {
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in $order { halt })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::FOR);
            check(actions[0].iter_var == "$x");
            check(actions[0].iter_source_var == "$order");
            check(actions[0].iter_source_field.empty());
            check(actions[0].body_actions.size() == 1);
        }

        it("parses for with field iteration") {
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in $order.items { halt })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::FOR);
            check(actions[0].iter_var == "$x");
            check(actions[0].iter_source_var == "$order");
            check(actions[0].iter_source_field == "items");
            check(actions[0].body_actions.size() == 1);
        }

        it("parses for with value list") {
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in ($user, $item, $order) { halt })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::FOR);
            check(actions[0].iter_source_list.size() == 3);
            check(actions[0].iter_source_list[0] == "$user");
            check(actions[0].iter_source_list[1] == "$item");
            check(actions[0].iter_source_list[2] == "$order");
        }

        it("allows declared global as for source") {
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in $results { halt })",
                make_bindings(),
                nullptr,
                std::unordered_set<std::string>{"$results"});

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::FOR);
            check(actions[0].iter_source_var == "$results");
        }

        it("fails on undeclared for source variable") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in $missing { halt })",
                make_bindings(),
                &err);

            check(actions.empty());
            check(err.find("RHS uses undeclared variable '$missing'") != std::string::npos);
        }

        it("fails on undeclared for value-list variable") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in ($item, $missing) { halt })",
                make_bindings(),
                &err);

            check(actions.empty());
            check(err.find("RHS uses undeclared variable '$missing'") != std::string::npos);
        }

        it("does not allow globals as update targets") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(update $results { count = 1 })",
                make_bindings(),
                &err,
                std::unordered_set<std::string>{"$results"});

            check(actions.empty());
            check(err.find("RHS uses undeclared variable '$results'") != std::string::npos);
        }

        it("allows update of for loop iteration variable") {
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in $order.items { update $x { processed = true } })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::FOR);
            check(actions[0].body_actions.size() == 1);
            check(actions[0].body_actions[0].type == RhsActionType::UPDATE);
            check(actions[0].body_actions[0].target_var == "$x");
        }
    }

    group("while") {
        it("parses while loop") {
            auto actions = rulesforge::test::parse_rhs(
                R"(while $user.count > 0 { update $user { count = $user.count - 1 } })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::WHILE);
            check(actions[0].condition != nullptr);
            check(actions[0].body_actions.size() == 1);
            check(actions[0].max_iterations == 1000);
        }
    }

    group("switch") {
        it("parses switch with cases and default") {
            auto actions = rulesforge::test::parse_rhs(
                R"(switch $user.level {
                       case 1 { halt }
                       case 2 { halt }
                       default { halt }
                   })",
                make_bindings());

            check(actions.size() == 1);
            check(actions[0].type == RhsActionType::SWITCH);
            check(actions[0].switch_expr != nullptr);
            check(actions[0].switch_cases.size() == 3);
            check(!actions[0].switch_cases[0].is_default);
            check(!actions[0].switch_cases[1].is_default);
            check(actions[0].switch_cases[2].is_default);
        }
    }

    group("break and continue") {
        it("parses break") {
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in $order.items { break })",
                make_bindings());

            check(actions[0].body_actions.size() == 1);
            check(actions[0].body_actions[0].type == RhsActionType::BREAK);
        }

        it("parses continue") {
            auto actions = rulesforge::test::parse_rhs(
                R"(for $x in $order.items { continue })",
                make_bindings());

            check(actions[0].body_actions.size() == 1);
            check(actions[0].body_actions[0].type == RhsActionType::CONTINUE);
        }
    }

    // ========================================================================
    // Multiple Actions
    // ========================================================================

    group("sequences") {
        it("parses multiple actions in sequence") {
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { age = 30 }
                   insert Log { msg = "updated" }
                   retract $item)",
                make_bindings());

            check(actions.size() == 3);
            check(actions[0].type == RhsActionType::UPDATE);
            check(actions[1].type == RhsActionType::INSERT);
            check(actions[2].type == RhsActionType::RETRACT);
        }
    }

    // ========================================================================
    // Error Cases
    // ========================================================================

    group("errors") {
        it("rejects external invoke actions") {
            std::string error;
            auto actions = rulesforge::test::parse_rhs(
                R"(invoke sendWebhook($user.id))", make_bindings(), &error);

            check_empty(actions);
            check_contains(error, "Expected action keyword");
        }

        it("rejects external calls in assignments") {
            std::string error;
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { score = pluginMetric($item.price, 2) })",
                make_bindings(), &error);

            check_empty(actions);
            check_not_empty(error);
        }

        it("returns empty on invalid syntax") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(gibberish stuff)", make_bindings(), &err);

            check(actions.empty());
            check(!err.empty());
        }

        it("reports missing brace") {
            std::string err;
            auto actions = rulesforge::test::parse_rhs(
                R"(update $user { x = 1)", make_bindings(), &err);

            check(actions.empty());
            check(!err.empty());
        }
    }
}

