#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"
#include "execution/rhs_backend_plan.hpp"
#include "execution/rhs_executor.hpp"
#include "../../parser/tests/rhs_test_support.hpp"
#include "test_helpers.hpp"
#include "tinytest.hpp"

static std::unique_ptr<StatefulSession> build_session(std::string const& drl) {
    ParsingResult result;
    auto kb = build_knowledge_base(drl, result);
    if (!result.success) throw_parse_failure(result);
    if (!kb) throw std::runtime_error("KnowledgeBase is null");
    auto session = kb->create_session();
    if (!session) throw std::runtime_error("Session is null");
    return session;
}

static Fact* find_fact_by_type(StatefulSession& session, std::string const& type) {
    for (int64_t i = 1; i <= session.get_next_fact_id(); ++i) {
        Fact* fact = session.get_fact_by_id(i);
        if (fact && fact->type == type) {
            return fact;
        }
    }
    return nullptr;
}

suite("RHS Control Flow") {
    it("executes the common expression AST with literal-first precedence, unary not and short circuit") {
        auto session = build_session(R"(
            declare Seed base: int active: bool end
            declare Result tight: int loose: int adjacent: int spaced: int end
            rule "SharedExpression"
            when
                $s: Seed()
            then
                if !$s.active && (true || (1 / 0 > 0)) {
                    insert Result {
                        tight = 1+2*3,
                        loose = 1 + 2 * 3,
                        adjacent = $s.base-1,
                        spaced = $s.base - 1
                    }
                }
            end
        )");
        auto seed = std::make_shared<Fact>();
        seed->type = "Seed";
        seed->fields["base"] = int64_t{42};
        seed->fields["active"] = false;
        session->add_fact(seed.get());
        session->fire_all_rules();
        auto* result = find_fact_by_type(*session, "Result");
        check(result != nullptr);
        if (!result) return;
        check_equal(std::get<int64_t>(result->fields["tight"]), int64_t{7});
        check_equal(std::get<int64_t>(result->fields["loose"]), int64_t{7});
        check_equal(std::get<int64_t>(result->fields["adjacent"]), int64_t{41});
        check_equal(std::get<int64_t>(result->fields["spaced"]), int64_t{41});
    }


    group("else if") {
        it("selects correct branch") {
            auto session = build_session(R"(
                declare Item
                    price: int
                    tier: String
                end
                rule "Classify"
                when
                    $item : Item(tier == "")
                then
                    if $item.price > 100 {
                        update $item { tier = "premium" }
                    } else if $item.price > 50 {
                        update $item { tier = "standard" }
                    } else {
                        update $item { tier = "budget" }
                    }
                end
            )");

            auto f1 = std::make_shared<Fact>();
            f1->type = "Item";
            f1->fields["price"] = int64_t(200);
            f1->fields["tier"] = std::string("");
            session->add_fact(f1.get());

            auto f2 = std::make_shared<Fact>();
            f2->type = "Item";
            f2->fields["price"] = int64_t(75);
            f2->fields["tier"] = std::string("");
            session->add_fact(f2.get());

            auto f3 = std::make_shared<Fact>();
            f3->type = "Item";
            f3->fields["price"] = int64_t(20);
            f3->fields["tier"] = std::string("");
            session->add_fact(f3.get());

            session->fire_all_rules();

            check(std::get<std::string>(f1->fields["tier"]) == "premium");
            check(std::get<std::string>(f2->fields["tier"]) == "standard");
            check(std::get<std::string>(f3->fields["tier"]) == "budget");
        }
    }

    group("insert typing") {
        it("coerces insert expression result to declared int field") {
            auto session = build_session(R"(
                declare Seed
                    base: int
                end
                declare Result
                    count: int
                end
                rule "Insert Typed Result"
                when
                    $s : Seed()
                then
                    insert Result { count = $s.base + 1 }
                end
            )");

            auto seed = std::make_shared<Fact>();
            seed->type = "Seed";
            seed->fields["base"] = int64_t(41);
            session->add_fact(seed.get());

            session->fire_all_rules();

            Fact* result = find_fact_by_type(*session, "Result");
            check(result != nullptr);
            check(std::holds_alternative<int64_t>(result->fields["count"]));
            check(std::get<int64_t>(result->fields["count"]) == 42);
        }

        it("coerces insertLogical expression result to declared int field") {
            auto session = build_session(R"(
                declare Seed
                    base: int
                end
                declare Result
                    count: int
                end
                rule "Insert Logical Typed Result"
                when
                    $s : Seed()
                then
                    insertLogical Result { count = $s.base + 1 }
                end
            )");

            auto seed = std::make_shared<Fact>();
            seed->type = "Seed";
            seed->fields["base"] = int64_t(6);
            session->add_fact(seed.get());

            session->fire_all_rules();

            Fact* result = find_fact_by_type(*session, "Result");
            check(result != nullptr);
            check(std::holds_alternative<int64_t>(result->fields["count"]));
            check(std::get<int64_t>(result->fields["count"]) == 7);
        }

        it("hard-fails RHS expression when a bound fact field is missing") {
            auto session = build_session(R"(
                declare Seed
                    base: int
                end
                declare Result
                    count: int
                end
                rule "Missing RHS Field"
                when
                    $s : Seed()
                then
                    insert Result { count = $s.base + 1 }
                end
            )");

            auto seed = std::make_shared<Fact>();
            seed->type = "Seed";
            session->add_fact(seed.get());

            bool threw = false;
            try {
                (void)session->fire_all_rules();
            } catch (std::runtime_error const& e) {
                threw = std::string(e.what()).find("RHS binding value not found: $s.base") != std::string::npos;
            }
            check(threw);
            check(find_fact_by_type(*session, "Result") == nullptr);
        }

        it("fails to build when RHS expression uses an undeclared variable") {
            ParsingResult result;
            auto kb = build_knowledge_base(R"(
                declare Seed
                    base: int
                end
                declare Result
                    count: int
                end
                rule "Missing RHS Global"
                when
                    $s : Seed()
                then
                    insert Result { count = $missing + 1 }
                end
            )", result);

            check(!result.success);
            check(kb == nullptr);
            check(!result.errors.empty());
            check(result.errors.front().message.find("RHS uses undeclared variable '$missing'")
                  != std::string::npos);
        }

        it("rejects compound values in RHS arithmetic") {
            auto session = build_session(R"(
                declare Seed
                    base: int
                    attrs: Map
                end
                declare Result
                    count: int
                end
                rule "Bad Field Expression"
                when
                    $s : Seed()
                then
                    insert Result { count = $s.attrs["label"] + 1 }
                end
            )");

            auto attrs = std::make_shared<ValueMap>();
            attrs->entries[std::string("label")] = make_typed_list({int64_t(10)});
            auto seed = std::make_shared<Fact>();
            seed->type = "Seed";
            seed->fields["base"] = int64_t(1);
            seed->fields["attrs"] = attrs;
            session->add_fact(seed.get());

            bool threw = false;
            try {
                (void)session->fire_all_rules();
            } catch (std::runtime_error const&) {
                threw = true;
            }
            check(threw);
            check(find_fact_by_type(*session, "Result") == nullptr);
        }

    }

    it("rejects an uncompiled MIR program at runtime") {
        rulesforge::RhsCompiledCommandProgram program;
        auto session = build_session("declare Placeholder\n value: int\nend\n");
        rulesforge::RhsExecutor executor(*session);
        Token token{};
        rulesforge::RhsBindingLayout bindings;

        bool threw = false;
        try {
            executor.execute(program, token, bindings, "Uncompiled MIR Program");
        } catch (std::runtime_error const& e) {
            threw = std::string(e.what()).find("not compiled") != std::string::npos;
        }
        check_equal(threw, true);
    }
}
