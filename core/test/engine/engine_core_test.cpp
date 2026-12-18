#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "execution/rhs_executor.hpp"
#include "runtime/stateful_session.hpp"
#include "rete/nodes/query.hpp"
#include "expression_descriptor.hpp"
#include "test_helpers.hpp"
#include "tinytest.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>

std::unique_ptr<StatefulSession> build_session(std::string const& drl) {
    ParsingResult result;
    auto kb = build_knowledge_base(drl, result);
    if (!result.success) throw_parse_failure(result);
    if (!kb) { throw std::runtime_error("KnowledgeBase is null"); }
    auto session = kb->create_session();
    if (!session) { throw std::runtime_error("Session is null"); }
    return session;
}

namespace {
char* duplicate_c_string(char const* value) {
    std::size_t const size = std::strlen(value) + 1;
    auto* result = static_cast<char*>(std::malloc(size));
    if (result == nullptr) {
        return nullptr;
    }
    std::memcpy(result, value, size);
    return result;
}

int native_predicate_equals_first_arg(void* ctx, int argc, char const** argv, char** out_result) {
    if (out_result == nullptr) {
        return 1;
    }
    auto const* expected = static_cast<char const*>(ctx);
    bool const matches = argc > 0 && argv != nullptr && argv[0] != nullptr
        && expected != nullptr && std::string(argv[0]) == expected;
    *out_result = duplicate_c_string(matches ? "true" : "false");
    return *out_result == nullptr ? 1 : 0;
}

int native_predicate_equals_two_args(void*, int argc, char const** argv, char** out_result) {
    if (out_result == nullptr) {
        return 1;
    }
    bool const matches = argc == 2
        && argv != nullptr
        && argv[0] != nullptr
        && argv[1] != nullptr
        && std::string(argv[0]) == argv[1];
    *out_result = duplicate_c_string(matches ? "true" : "false");
    return *out_result == nullptr ? 1 : 0;
}

int native_predicate_first_arg_is_raw_gold(void*, int argc, char const** argv, char** out_result) {
    if (out_result == nullptr) {
        return 1;
    }
    bool const matches = argc > 0
        && argv != nullptr
        && argv[0] != nullptr
        && std::string(argv[0]) == "gold";
    *out_result = duplicate_c_string(matches ? "true" : "false");
    return *out_result == nullptr ? 1 : 0;
}

int native_predicate_numeric_equals_two_args(void*, int argc, char const** argv, char** out_result) {
    if (out_result == nullptr) {
        return 1;
    }
    bool matches = false;
    if (argc == 2 && argv != nullptr && argv[0] != nullptr && argv[1] != nullptr) {
        char* lhs_end = nullptr;
        char* rhs_end = nullptr;
        double const lhs = std::strtod(argv[0], &lhs_end);
        double const rhs = std::strtod(argv[1], &rhs_end);
        matches = lhs_end != argv[0]
            && rhs_end != argv[1]
            && lhs_end != nullptr
            && rhs_end != nullptr
            && *lhs_end == '\0'
            && *rhs_end == '\0'
            && std::abs(lhs - rhs) < 0.000001;
    }
    *out_result = duplicate_c_string(matches ? "true" : "false");
    return *out_result == nullptr ? 1 : 0;
}

void check_build_fails_with(std::string const& drl, std::string const& expected_message) {
    ParsingResult result;
    auto kb = build_knowledge_base(drl, result);
    check(kb == nullptr);
    check(!result.success);
    check(!result.errors.empty());
    if (!result.errors.empty()) {
        check(result.errors.front().message.find(expected_message) != std::string::npos);
    }
}

} // namespace

suite("RFL Engine") {
    group("DataBind schema import") {
        it("builds rule-visible declarations from DataBind schema") {
            auto schema_path = std::filesystem::temp_directory_path()
                / "rulesforge_schema_import_engine_core.schema";
            {
                std::ofstream schema(schema_path, std::ios::binary);
                schema << "schema Market [id(7), version(1), byte_order(little)]; "
                          "enum Tier <uint8> { Bronze = 1; Silver = 2; } "
                          "message Customer { int32 age; Tier tier; uuid id; "
                          "list<string> tags; map<string,int32> scores; string name; }";
            }

            std::string const drl = std::string("import schema \"")
                + schema_path.generic_string()
                + R"("
                    rule "adult customer"
                    when
                        $c : Customer(age >= 18 && name == "Ada")
                    then
                    end
                )";

            ParsingResult result;
            auto kb = build_knowledge_base(drl, result, "schema_import_test.rfl");
            if (!result.success) {
                throw_parse_failure(result);
            }

            check(kb != nullptr);
            auto const& declarations = kb->get_parser_state().parsed_declarations;
            auto it = std::find_if(declarations.begin(), declarations.end(),
                                   [](ParsedDeclaration const& decl) {
                                       return decl.type_name == "Customer";
                                   });
            check(it != declarations.end());
            if (it != declarations.end()) {
                check(it->fields.size() == 6);
                check(it->fields[0].name == "age");
                check(it->fields[0].type == FT_Int);
                check(it->fields[1].name == "tier");
                check(it->fields[1].type == FT_Enum);
                check(it->fields[1].type_params.size() == 1);
                check(it->fields[1].type_params[0].base_type == FT_Enum);
                check(it->fields[1].type_params[0].custom_type == "Tier");
                check(it->fields[2].name == "id");
                check(it->fields[2].type == FT_Uuid);
                check(it->fields[3].name == "tags");
                check(it->fields[3].type == FT_List);
                check(it->fields[4].name == "scores");
                check(it->fields[4].type == FT_Map);
                check(it->fields[5].name == "name");
                check(it->fields[5].type == FT_String);
            }
            check(kb->get_parser_state().parsed_enums.size() == 1);
        }

        it("allows schema input types with RFL internal derived facts") {
            auto schema_path = std::filesystem::temp_directory_path()
                / "rulesforge_schema_import_with_internal_decl.schema";
            {
                std::ofstream schema(schema_path, std::ios::binary);
                schema << "schema Market [id(17), version(1), byte_order(little)]; "
                          "message Customer { int32 age; string name; }";
            }

            std::string const drl = std::string("import schema \"")
                + schema_path.generic_string()
                + R"("
                    declare Alert
                        message: String
                    end

                    rule "adult customer alert"
                    when
                        $c : Customer(age >= 18)
                    then
                        insert Alert { message = $c.name }
                    end

                    query Alerts() returns ($a: Alert)
                        $a : Alert()
                    end
                )";

            ParsingResult result;
            auto kb = build_knowledge_base(drl, result, "schema_internal_decl_test.rfl");
            if (!result.success) {
                throw_parse_failure(result);
            }
            auto session = kb->create_session();

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["age"] = static_cast<int64_t>(42);
            customer->fields["name"] = std::string("Ada");
            session->add_fact(customer);

            check(session->fire_all_rules() == 1);
            auto alerts = session->execute_query("Alerts");
            check(alerts.size() == 1);
            if (!alerts.empty()) {
                auto message = alerts.single().getFieldAs<std::string>("$a", "message");
                check(message.has_value());
                check(*message == "Ada");
            }

            std::filesystem::remove(schema_path);
        }

        it("rejects RFL declarations that conflict with schema input types") {
            auto schema_path = std::filesystem::temp_directory_path()
                / "rulesforge_schema_import_conflict.schema";
            {
                std::ofstream schema(schema_path, std::ios::binary);
                schema << "schema Market [id(18), version(1), byte_order(little)]; "
                          "message Customer { int32 age; }";
            }

            std::string const drl = std::string("import schema \"")
                + schema_path.generic_string()
                + R"("
                    declare Customer
                        status: String
                    end
                )";

            check_build_fails_with(drl, "conflicts with DataBind schema type 'Customer'");
            std::filesystem::remove(schema_path);
        }

    }

    group("Enums") {
        it("matches and copies canonical enum values through native rules") {
            auto session = build_session(R"(
                package catalog
                enum Currency
                    CNY
                    USD
                end
                enum Priority<uint64> LOW, HIGH end

                declare Price
                    currency: Currency
                    priority: Priority
                end

                declare Result
                    currency: Currency
                    priority: Priority
                end

                rule "Seed USD"
                when
                    not Price(currency == Currency.USD)
                then
                    insert Price { currency = Currency.USD, priority = Priority.HIGH }
                end

                rule "Copy USD"
                when
                    $price : Price(currency in (Currency.USD) && priority > Priority.LOW)
                    eval($price.currency == catalog.Currency.USD)
                    not Result(currency == $price.currency)
                then
                    if $price.priority == Priority.HIGH {
                        insert Result { currency = $price.currency, priority = Priority.LOW }
                    }
                end

                rule "Raise priority"
                when
                    $result : Result(priority == Priority.LOW)
                then
                    update $result { priority = Priority.HIGH }
                end

                query Results() returns ($result: Result)
                    $result : Result(currency != Currency.CNY && !(priority in (Priority.LOW)))
                end
            )");

            check_equal(session->fire_all_rules(), 3);
            auto results = session->execute_query("Results");
            check_equal(results.size(), 1u);
            auto currency = results.single().getFieldAs<EnumValue>("$result", "currency");
            check(currency.has_value());
            check_equal(currency->type_name, std::string("catalog.Currency"));
            check_equal(currency->item_name, std::string("USD"));
            check(currency->value == EnumNumericValue{int64_t{1}});
            auto priority = results.single().getFieldAs<EnumValue>("$result", "priority");
            check(priority.has_value());
            check_equal(priority->type_name, std::string("catalog.Priority"));
            check_equal(priority->item_name, std::string("HIGH"));
            check(priority->value == EnumNumericValue{uint64_t{1}});
        }

        it("rejects wrong enum identity and non-enum values before RETE admission") {
            auto session = build_session(R"(
                enum Status Pending, Paid end
                declare Order status: Status end
                query Paid() returns ($order: Order)
                    $order: Order(status == Status.Paid)
                end
            )");
            auto* valid_order = session->create_fact("Order");
            valid_order->fields["status"] = ConstraintValue{EnumValue{"Status", int64_t{1}, "Paid"}};
            session->add_fact(valid_order);

            for (auto invalid_status : {ConstraintValue{EnumValue{"Other", int64_t{1}, "Paid"}},
                                        ConstraintValue{std::string("Paid")},
                                        ConstraintValue{int64_t{1}}}) {
                auto* bad = session->create_fact("Order");
                bad->fields["status"] = std::move(invalid_status);
                check_throws_as(session->add_fact(bad), SchemaValidationException);
            }
            auto paid = session->execute_query("Paid");
            check_equal(paid.size(), 1u);
            auto status = paid.single().getFieldAs<EnumValue>("$order", "status");
            check(status.has_value());
            check_equal(status->type_name, std::string("Status"));
        }

        it("matches a named enum below nested list and map indices and rejects wrong enum types") {
            auto session = build_session(R"(
                package catalog
                enum Status Pending, Paid end
                enum Other Pending, Paid end
                declare Order routes: List<Map<String, List<Status>>> end
                query Paid() returns ($order: Order)
                    $order: Order(routes[0]["west"][0] == Status.Paid)
                end
            )");
            {
                auto route = std::make_shared<ValueMap>();
                route->entries[std::string("west")] = make_typed_list({EnumValue{"catalog.Status", int64_t{1}, "Paid"}});
                auto* order = session->create_fact("catalog.Order");
                order->fields["routes"] = make_typed_list({std::move(route)});
                session->add_fact(order);
            }
            {
                auto route = std::make_shared<ValueMap>();
                route->entries[std::string("west")] = make_typed_list({EnumValue{"catalog.Other", int64_t{1}, "Paid"}});
                auto* order = session->create_fact("catalog.Order");
                order->fields["routes"] = make_typed_list({std::move(route)});
                check_throws_as(session->add_fact(order), SchemaValidationException);
            }

            auto paid = session->execute_query("Paid");
            check_equal(paid.size(), 1u);
            auto status = paid.single().getFieldAs<EnumValue>("$order", "routes[0][\"west\"][0]");
            check(status.has_value());
            check_equal(status->type_name, std::string("catalog.Status"));
        }

        it("copies compatible nested enum collections through a rule update") {
            auto session = build_session(R"(
                enum Status Pending, Paid end
                declare Order routes: List<Map<String, List<Status>>> pending: boolean end
                declare Source routes: List<Map<String, List<Status>>> end
                rule "Copy routes" when
                    $order: Order(pending == true)
                    Source($routes: routes)
                then
                    update $order { routes = $routes, pending = false }
                end
                query Paid() returns ($order: Order)
                    $order: Order(routes[0]["west"][0] == Status.Paid)
                end
            )");
            auto route = std::make_shared<ValueMap>();
            route->entries[std::string("west")] = make_typed_list({EnumValue{"Status", int64_t{1}, "Paid"}});
            auto* source = session->create_fact("Source");
            source->fields["routes"] = make_typed_list({std::move(route)});
            auto* order = session->create_fact("Order");
            order->fields["routes"] = make_typed_list();
            order->fields["pending"] = true;
            session->add_facts(std::vector<Fact*>{source, order});

            check_equal(session->execute_query("Paid").size(), 0u);
            check_equal(session->fire_all_rules(), 1);
            check_equal(session->execute_query("Paid").size(), 1u);
        }
    }

    group("Simple Rule Fire") {
        it("fires rule and inserts fact") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                end
                declare Adult
                    name: String
                end
                rule "Find Adults"
                when
                    $p : Person(age >= 18)
                then
                    insert Adult { name = $p.name }
                end
            )");

            auto person = std::make_shared<Fact>();
            person->type = "Person";
            person->fields["name"] = "John";
            person->fields["age"] = (int64_t)25;

            session->add_fact(person);
            rulesforge::rhs_prof::reset_stats();
            int fired = session->fire_all_rules();
            auto stats = rulesforge::rhs_prof::get_stats();

            check(fired == 1);
            check(session->get_fact_count() == 2);
            check(stats.cpp_action_plan_exec_count == 1);
            check(stats.cpp_action_plan_error_count == 0);
        }

        it("fires linear multi-action RHS through C++ action plan") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                end
                declare Adult
                    name: String
                end
                declare Audit
                    name: String
                end
                rule "Find Adults With Audit"
                when
                    $p : Person(age >= 18)
                then
                    insert Adult { name = $p.name }
                    insert Audit { name = $p.name }
                end
            )");

            auto person = std::make_shared<Fact>();
            person->type = "Person";
            person->fields["name"] = "John";
            person->fields["age"] = (int64_t)25;

            session->add_fact(person);
            rulesforge::rhs_prof::reset_stats();
            int fired = session->fire_all_rules();
            auto stats = rulesforge::rhs_prof::get_stats();

            check(fired == 1);
            check(session->get_fact_count() == 3);
            check(stats.cpp_action_plan_exec_count == 1);
            check(stats.cpp_action_plan_error_count == 0);
            check(stats.expression_error_count == 0);
        }

        it("assigns bare fact references as fact ids through RHS value binding") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                end
                declare Ref
                    factId: int
                end
                rule "Capture Fact Id"
                when
                    $p : Person(age >= 18)
                then
                    insert Ref { factId = $p }
                end
            )");

            auto person = std::make_shared<Fact>();
            person->type = "Person";
            person->fields["name"] = "John";
            person->fields["age"] = (int64_t)25;

            session->add_fact(person);
            rulesforge::rhs_prof::reset_stats();
            int fired = session->fire_all_rules();
            auto stats = rulesforge::rhs_prof::get_stats();

            check(fired == 1);
            check(stats.cpp_action_plan_exec_count == 1);
            check(stats.cpp_action_plan_error_count == 0);
            Fact* ref = nullptr;
            for (int64_t id = 1; id <= session->get_next_fact_id(); ++id) {
                Fact* fact = session->get_fact_by_id(id);
                if (fact && fact->type == "Ref") {
                    ref = fact;
                    break;
                }
            }
            check(ref != nullptr);
            check(std::holds_alternative<int64_t>(ref->fields["factId"]));
            check(std::get<int64_t>(ref->fields["factId"]) == person->id);
        }

        it("executes if branches with multiple commands through C++ action plan") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                    tier: String
                    processed: int
                end
                declare Audit
                    label: String
                end
                rule "Classify With Audit"
                when
                    $p : Person(age >= 18 && processed == 0)
                then
                    if $p.age >= 65 {
                        update $p { tier = "senior", processed = 1 }
                        insert Audit { label = "senior" }
                    } else {
                        update $p { tier = "adult", processed = 1 }
                        insert Audit { label = "adult" }
                    }
                end
            )");

            auto person = std::make_shared<Fact>();
            person->type = "Person";
            person->fields["name"] = "Jane";
            person->fields["age"] = int64_t(70);
            person->fields["tier"] = std::string("");
            person->fields["processed"] = int64_t(0);

            session->add_fact(person);
            rulesforge::rhs_prof::reset_stats();
            int fired = session->fire_all_rules();
            auto stats = rulesforge::rhs_prof::get_stats();

            check(fired == 1);
            check(session->get_fact_count() == 2);
            check(std::get<std::string>(person->fields["tier"]) == "senior");
            check(std::get<int64_t>(person->fields["processed"]) == 1);
            check(stats.cpp_action_plan_exec_count == 1);
            check(stats.cpp_action_plan_error_count == 0);
            check_equal(stats.expression_exec_count, 1u);
        }

        it("executes else-if branches through C++ action plan") {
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

            auto premium = std::make_shared<Fact>();
            premium->type = "Item";
            premium->fields["price"] = int64_t(200);
            premium->fields["tier"] = std::string("");

            auto standard = std::make_shared<Fact>();
            standard->type = "Item";
            standard->fields["price"] = int64_t(75);
            standard->fields["tier"] = std::string("");

            auto budget = std::make_shared<Fact>();
            budget->type = "Item";
            budget->fields["price"] = int64_t(20);
            budget->fields["tier"] = std::string("");

            session->add_fact(premium);
            session->add_fact(standard);
            session->add_fact(budget);

            rulesforge::rhs_prof::reset_stats();
            int fired = session->fire_all_rules();
            auto stats = rulesforge::rhs_prof::get_stats();

            check(fired == 3);
            check(std::get<std::string>(premium->fields["tier"]) == "premium");
            check(std::get<std::string>(standard->fields["tier"]) == "standard");
            check(std::get<std::string>(budget->fields["tier"]) == "budget");
            check(stats.cpp_action_plan_exec_count == 3);
            check(stats.cpp_action_plan_error_count == 0);
            // Sub-microsecond condition evaluation may legitimately round to zero.
        }

        it("inserts results for each matched collection element") {
            auto session = build_session(R"(
                declare Item
                    value: int
                end
                declare Container
                    items: List<Item>
                end
                declare Result
                    value: int
                end
                rule "Unnest Results"
                when
                    $c : Container()
                    $item : Item() from unnest($c.items)
                then
                    insert Result { value = $item.value }
                end
            )");

            auto first = std::make_shared<Fact>();
            first->type = "Item";
            first->fields["value"] = int64_t(10);

            auto second = std::make_shared<Fact>();
            second->type = "Item";
            second->fields["value"] = int64_t(20);

            auto container = std::make_shared<Fact>();
            container->type = "Container";
            container->fields["items"] = FactList{{first.get(), second.get()}};

            session->add_fact(first);
            session->add_fact(second);
            session->add_fact(container);
            rulesforge::rhs_prof::reset_stats();
            int fired = session->fire_all_rules();
            auto stats = rulesforge::rhs_prof::get_stats();

            check_equal(fired, 2);
            check(session->get_fact_count() == 5);
            std::vector<int64_t> result_values;
            for (int64_t id = 1; id <= session->get_next_fact_id(); ++id) {
                Fact* fact = session->get_fact_by_id(id);
                if (fact && fact->type == "Result") {
                    auto it = fact->fields.find("value");
                    if (it != fact->fields.end() && std::holds_alternative<int64_t>(it->second)) {
                        result_values.push_back(std::get<int64_t>(it->second));
                    }
                }
            }
            std::sort(result_values.begin(), result_values.end());
            check(result_values.size() == 2);
            check(result_values[0] == 10);
            check(result_values[1] == 20);
            check_equal(stats.cpp_action_plan_exec_count, 2u);
            check(stats.cpp_action_plan_error_count == 0);
        }

        it("assigns scalar int double and string values through C++ expression evaluator") {
            auto session = build_session(R"(
                declare Order
                    quantity: int
                    unitPrice: double
                    total: double
                    label: String
                    count: int
                end
                rule "Calculate Order"
                when
                    $o : Order(count == 0)
                then
                    update $o {
                        total = $o.quantity * $o.unitPrice,
                        label = "calculated",
                        count = $o.quantity + 1
                    }
                end
            )");

            auto order = std::make_shared<Fact>();
            order->type = "Order";
            order->fields["quantity"] = int64_t(3);
            order->fields["unitPrice"] = 12.5;
            order->fields["total"] = 0.0;
            order->fields["label"] = std::string("");
            order->fields["count"] = int64_t(0);

            session->add_fact(order);
            rulesforge::rhs_prof::reset_stats();
            int fired = session->fire_all_rules();
            auto stats = rulesforge::rhs_prof::get_stats();

            check(fired == 1);
            check(std::holds_alternative<double>(order->fields["total"]));
            check(std::abs(std::get<double>(order->fields["total"]) - 37.5) < 0.0001);
            check(std::get<std::string>(order->fields["label"]) == "calculated");
            check(std::get<int64_t>(order->fields["count"]) == 4);
            check(stats.expression_error_count == 0);
        }

        it("reads all update assignments from the pre-action state") {
            auto session = build_session(R"(
                declare Pair left: int right: int pending: boolean end
                rule "Swap" when
                    $p: Pair(pending == true)
                then
                    update $p { left = $p.right, right = $p.left + 0, pending = false }
                end
                query Swapped() returns ($p: Pair)
                    $p: Pair(left == 11 && right == 7 && pending == false)
                end
            )");

            auto pair = std::make_shared<Fact>();
            pair->type = "Pair";
            pair->fields["left"] = int64_t{7};
            pair->fields["right"] = int64_t{11};
            pair->fields["pending"] = true;
            session->add_fact(pair);

            check_equal(session->fire_all_rules(), 1);
            check_equal(std::get<int64_t>(pair->fields["left"]), int64_t{11});
            check_equal(std::get<int64_t>(pair->fields["right"]), int64_t{7});
            check_equal(session->runtime_counters().propagate_modify_calls, 1u);
            check_equal(session->execute_query("Swapped").size(), 1u);
        }

        it("assigns a list from an explicit input fact") {
            auto session = build_session(R"(
                declare Trigger
                    flag: int
                    results: List<int>
                end
                declare Snapshot
                    items: List<int>
                    itemCount: int
                end
                rule "Use Input List"
                when
                    $t : Trigger(flag == 1)
                then
                    insert Snapshot { items = $t.results, itemCount = $t.results.size }
                end
            )");

            auto trigger = std::make_shared<Fact>();
            trigger->type = "Trigger";
            trigger->fields["flag"] = int64_t(1);
            trigger->fields["results"] = make_typed_list({int64_t(10), int64_t(20)});
            session->add_fact(trigger);

            rulesforge::rhs_prof::reset_stats();
            int fired = session->fire_all_rules();
            auto stats = rulesforge::rhs_prof::get_stats();

            Fact* snapshot = nullptr;
            for (int64_t id = 1; id <= session->get_next_fact_id(); ++id) {
                Fact* fact = session->get_fact_by_id(id);
                if (fact && fact->type == "Snapshot") {
                    snapshot = fact;
                    break;
                }
            }

            check(fired == 1);
            check(snapshot != nullptr);
            auto list_field = snapshot->get_field("items");
            check(list_field.has_value());
            auto list_ptr = std::get_if<std::shared_ptr<TypedList>>(&*list_field);
            check(list_ptr != nullptr);
            check(*list_ptr != nullptr);
            check((*list_ptr)->values.size() == 2);
            auto item_count = snapshot->get_field("itemCount");
            check(item_count.has_value());
            check(std::get<int64_t>(*item_count) == 2);
            check(stats.expression_error_count == 0);
        }

        it("filters alpha int fields with non-equality comparison") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                end
                rule "Find Adults"
                when
                    Person(age > 18)
                then
                end
            )");

            auto minor = std::make_shared<Fact>();
            minor->type = "Person";
            minor->fields["name"] = "Alice";
            minor->fields["age"] = (int64_t)18;

            auto adult = std::make_shared<Fact>();
            adult->type = "Person";
            adult->fields["name"] = "Bob";
            adult->fields["age"] = (int64_t)19;

            session->add_fact(minor);
            session->add_fact(adult);

            check(session->fire_all_rules() == 1);
        }

        it("fails alpha numeric comparison on runtime type mismatch") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                end
                rule "Find Adults"
                when
                    Person(age > 18)
                then
                end
            )");

            auto mismatched = std::make_shared<Fact>();
            mismatched->type = "Person";
            mismatched->fields["name"] = "TypeMismatch";
            mismatched->fields["age"] = std::string("old");

            auto adult = std::make_shared<Fact>();
            adult->type = "Person";
            adult->fields["name"] = "Bob";
            adult->fields["age"] = int64_t(19);

            check_throws_as(session->add_fact(mismatched), SchemaValidationException);
            session->add_fact(adult);
            check(session->fire_all_rules() == 1);
        }

        it("matches alpha numeric comparison after field is modified to matching numeric value") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                end
                rule "Find Adults"
                when
                    Person(age > 18)
                then
                end
            )");

            auto person = std::make_shared<Fact>();
            person->type = "Person";
            person->fields["name"] = "Pat";
            person->fields["age"] = int64_t(17);

            session->add_fact(person);
            check(session->fire_all_rules() == 0);

            session->update_fact(person.get(), [](Fact& fact) {
                fact.fields["age"] = int64_t(19);
            });

            check(session->fire_all_rules() == 1);
        }

        it("does not fire alpha numeric comparison after matching fact is retracted") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                end
                rule "Find Adults"
                when
                    Person(age > 18)
                then
                end
            )");

            auto person = std::make_shared<Fact>();
            person->type = "Person";
            person->fields["name"] = "Retracted";
            person->fields["age"] = int64_t(21);

            session->add_fact(person);
            session->retract_fact(person);

            check(session->fire_all_rules() == 0);
        }

        it("filters alpha numeric comparison during batch assert") {
            auto session = build_session(R"(
                declare Person
                    name: String
                    age: int
                end
                rule "Find Adults"
                when
                    Person(age > 18)
                then
                end
            )");

            auto minor = std::make_shared<Fact>();
            minor->type = "Person";
            minor->fields["name"] = "Minor";
            minor->fields["age"] = int64_t(18);

            auto adult = std::make_shared<Fact>();
            adult->type = "Person";
            adult->fields["name"] = "Adult";
            adult->fields["age"] = int64_t(19);

            auto senior = std::make_shared<Fact>();
            senior->type = "Person";
            senior->fields["name"] = "Senior";
            senior->fields["age"] = int64_t(70);

            session->add_facts(std::vector<std::shared_ptr<Fact>>{minor, adult, senior});

            check(session->fire_all_rules() == 2);
        }

        it("filters alpha mixed int and double numeric comparison") {
            auto session = build_session(R"(
                declare Score
                    value: int
                end
                rule "Find High Scores"
                when
                    Score(value > 10.5)
                then
                end
            )");

            auto low = std::make_shared<Fact>();
            low->type = "Score";
            low->fields["value"] = int64_t(10);

            auto high = std::make_shared<Fact>();
            high->type = "Score";
            high->fields["value"] = int64_t(11);

            session->add_fact(low);
            session->add_fact(high);

            check(session->fire_all_rules() == 1);
        }

        it("filters alpha double fields with non-equality comparison") {
            auto session = build_session(R"(
                declare Order
                    amount: double
                end
                rule "Find High Value Orders"
                when
                    Order(amount > 500.0)
                then
                end
            )");

            auto small = std::make_shared<Fact>();
            small->type = "Order";
            small->fields["amount"] = 500.0;

            auto large = std::make_shared<Fact>();
            large->type = "Order";
            large->fields["amount"] = 500.5;

            session->add_fact(small);
            session->add_fact(large);

            check(session->fire_all_rules() == 1);
        }

    group("Join Condition") {
        it("joins facts correctly") {
            auto session = build_session(R"(
                declare Customer
                    id: int
                    name: String
                end
                declare Order
                    customerId: int
                    item: String
                end
                rule "Find Customer Orders"
                when
                    $c : Customer($id : id)
                    $o : Order(customerId == $id)
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = (int64_t)123;
            customer->fields["name"] = "Acme Inc.";

            auto order = std::make_shared<Fact>();
            order->type = "Order";
            order->fields["customerId"] = (int64_t)123;
            order->fields["item"] = "Anvil";

            session->add_fact(customer);
            session->add_fact(order);

            check(session->fire_all_rules() == 1);
        }

        it("joins int fields with non-equality comparison") {
            auto session = build_session(R"(
                declare Customer
                    id: int
                end
                declare Order
                    customerId: int
                    item: String
                end
                rule "Find Later Customer Orders"
                when
                    $c : Customer($id : id)
                    $o : Order(customerId > $id)
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = (int64_t)123;

            auto later_order = std::make_shared<Fact>();
            later_order->type = "Order";
            later_order->fields["customerId"] = (int64_t)124;
            later_order->fields["item"] = "Anvil";

            auto same_order = std::make_shared<Fact>();
            same_order->type = "Order";
            same_order->fields["customerId"] = (int64_t)123;
            same_order->fields["item"] = "Hammer";

            session->add_fact(customer);
            session->add_fact(later_order);
            session->add_fact(same_order);

            check(session->fire_all_rules() == 1);
        }

        it("treats join numeric comparison type mismatch as non-match") {
            auto session = build_session(R"(
                declare Customer
                    id: int
                end
                declare Order
                    customerId: int
                end
                rule "Find Later Customer Orders"
                when
                    $c : Customer($id : id)
                    $o : Order(customerId > $id)
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = int64_t(123);

            auto mismatched_order = std::make_shared<Fact>();
            mismatched_order->type = "Order";
            mismatched_order->fields["customerId"] = std::string("later");

            auto later_order = std::make_shared<Fact>();
            later_order->type = "Order";
            later_order->fields["customerId"] = int64_t(124);

            session->add_fact(customer);
            check_throws_as(session->add_fact(mismatched_order), SchemaValidationException);
            session->add_fact(later_order);
            check(session->fire_all_rules() == 1);
        }

        it("joins mixed int and double numeric comparison") {
            auto session = build_session(R"(
                declare Customer
                    limit: int
                end
                declare Order
                    amount: double
                end
                rule "Find Orders Above Customer Limit"
                when
                    $c : Customer($limit : limit)
                    $o : Order(amount > $limit)
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["limit"] = int64_t(100);

            auto low_order = std::make_shared<Fact>();
            low_order->type = "Order";
            low_order->fields["amount"] = 100.0;

            auto high_order = std::make_shared<Fact>();
            high_order->type = "Order";
            high_order->fields["amount"] = 100.5;

            session->add_fact(customer);
            session->add_fact(low_order);
            session->add_fact(high_order);

            check(session->fire_all_rules() == 1);
        }

        it("joins double fields with non-equality comparison") {
            auto session = build_session(R"(
                declare Customer
                    limit: double
                end
                declare Order
                    amount: double
                end
                rule "Find Orders Above Customer Limit"
                when
                    $c : Customer($limit : limit)
                    $o : Order(amount > $limit)
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["limit"] = 500.0;

            auto high_order = std::make_shared<Fact>();
            high_order->type = "Order";
            high_order->fields["amount"] = 500.5;

            auto low_order = std::make_shared<Fact>();
            low_order->type = "Order";
            low_order->fields["amount"] = 500.0;

            session->add_fact(customer);
            session->add_fact(high_order);
            session->add_fact(low_order);

            check(session->fire_all_rules() == 1);
        }

        it("treats missing join fields as non-matches instead of synthetic nil") {
            auto session = build_session(R"(
                declare Pattern
                    expected: String
                end
                declare Document
                    text: String
                end
                rule "Find Expected Text"
                when
                    $p : Pattern($expected : expected)
                    $d : Document(text == $expected)
                then
                end
            )");

            auto pattern = std::make_shared<Fact>();
            pattern->type = "Pattern";
            pattern->fields["expected"] = "Gold";

            auto missing_expected = std::make_shared<Fact>();
            missing_expected->type = "Pattern";

            auto matching = std::make_shared<Fact>();
            matching->type = "Document";
            matching->fields["text"] = "Gold";

            session->add_fact(pattern);
            session->add_fact(missing_expected);
            session->add_fact(matching);

            check(session->fire_all_rules() == 1);
        }

        it("fails on a present nonnumeric join expression operand") {
            auto session = build_session(R"(
                declare Customer
                    limit: double
                end
                declare Order
                    amount: double
                    multiplier: double
                end
                rule "Find Orders Above Adjusted Customer Limit"
                when
                    $c : Customer($limit : limit)
                    $o : Order(amount > ($c.limit * $multiplier))
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["limit"] = 100.0;

            auto mismatched = std::make_shared<Fact>();
            mismatched->type = "Order";
            mismatched->fields["amount"] = 250.0;
            mismatched->fields["multiplier"] = std::string("2.0");

            session->add_fact(customer);
            check_throws_as(session->add_fact(mismatched), SchemaValidationException);
        }

        it("treats missing join expression fields as non-matches") {
            auto session = build_session(R"(
                declare Customer
                    limit: double
                end
                declare Order
                    amount: double
                    multiplier: double
                end
                rule "Find Orders Above Adjusted Customer Limit"
                when
                    $c : Customer($limit : limit)
                    $o : Order(amount > ($c.limit * $multiplier))
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["limit"] = 100.0;

            auto missing_multiplier = std::make_shared<Fact>();
            missing_multiplier->type = "Order";
            missing_multiplier->fields["amount"] = 250.0;

            auto matching = std::make_shared<Fact>();
            matching->type = "Order";
            matching->fields["amount"] = 250.0;
            matching->fields["multiplier"] = 2.0;

            session->add_fact(customer);
            session->add_fact(missing_multiplier);
            session->add_fact(matching);

            check(session->fire_all_rules() == 1);
        }
    }

    group("Boolean predicate trees") {
        it("matches compound negation and keeps disjunctions inside query and quantified patterns") {
            auto session = build_session(R"(
                declare Pair left: int right: int end
                declare Gate id: int end
                query selected() returns ($pair: Pair)
                    $pair: Pair(!(left == 1 && right == 2))
                end
                query overlapping() returns ($pair: Pair)
                    $pair: Pair(left == 1 || right == 2)
                end
                query absent() returns ($gate: Gate)
                    $gate: Gate()
                    not Pair(left == 1 || right == 2)
                end
            )");
            auto* gate = session->create_fact("Gate");
            gate->fields["id"] = int64_t{1};
            session->add_fact(gate);
            check_equal(session->execute_query("absent").size(), 1u);
            for (auto const& [left, right] : {std::pair{1, 2}, std::pair{1, 3}, std::pair{4, 2}, std::pair{4, 3}}) {
                auto* pair = session->create_fact("Pair");
                pair->fields["left"] = static_cast<int64_t>(left);
                pair->fields["right"] = static_cast<int64_t>(right);
                session->add_fact(pair);
            }
            session->add_fact(session->create_fact("Pair"));
            check_equal(session->execute_query("selected").size(), 3u);
            check_equal(session->execute_query("overlapping").size(), 3u);
            check(session->execute_query("absent").empty());
        }
    }

    group("Conditional Join") {
        it("uses the same typed columns for host queries and rule joins without collapsing tuples") {
            auto session = build_session(R"(
                declare Order amount: int end
                declare Tag id: int end
                declare Limit floor: int end
                declare Result amount: int end
                query qualifying($floor: int) returns ($amount: int, $order: Order)
                    $order: Order($amount: amount && amount >= $floor)
                    Tag()
                end
                query composed($limit: int) returns ($o: Order, $amount: int)
                    query qualifying($limit + 1) into ($amount, $o)
                end
                query total($floor: int) returns ($sum: int)
                    $sum: Number() from accumulate(Order(amount >= $floor), sum(amount))
                end
                query outputs() returns ($result: Result)
                    $result: Result()
                end
                rule "Use typed query" when
                    $limit: Limit()
                    query composed($limit.floor) into ($order, $amount)
                then
                    insertLogical Result { amount = $amount }
                end
            )");
            auto add = [&](char const* type, char const* name, int64_t value) {
                auto* fact = session->create_fact(type);
                fact->fields[name] = value;
                session->add_fact(fact);
                return fact;
            };
            auto* order = add("Order", "amount", 7);
            auto* first = add("Tag", "id", 1);
            auto* second = add("Tag", "id", 2);
            add("Limit", "floor", 6);

            auto result = session->execute_query("qualifying", {ConstraintValue{int64_t{7}}});
            check(result.success());
            check_equal(result.size(), 2u);
            check_equal(result.columns().at(0), std::string("$amount"));
            check_equal(result.columns().at(1), std::string("$order"));
            for (auto row : result) {
                check(row.get("$order") == order);
                check(row.getValue("$amount") == ConstraintValue{int64_t{7}});
            }
            check(!session->execute_query("qualifying").success());
            check(!session->execute_query("qualifying", {ConstraintValue{std::string("7")}}).success());
            check(session->execute_query("qualifying", {ConstraintValue{int64_t{8}}}).empty());

            auto fact_count = session->get_fact_count();
            for (int i = 0; i < 16; ++i) {
                auto total = session->execute_query("total", {ConstraintValue{int64_t{7}}});
                check(total.single().getValue("$sum") == ConstraintValue{int64_t{7}});
            }
            check_equal(session->get_fact_count(), fact_count);

            check_equal(session->fire_all_rules(), 2);
            check_equal(session->execute_query("outputs").size(), 2u);
            session->retract_fact(first);
            check_equal(session->execute_query("outputs").size(), 1u);
            session->retract_fact(second);
            check(session->execute_query("outputs").empty());
        }

        it("checks nested query arguments before propagation") {
            auto session = build_session(R"(
                query values($items: Map<String, List<int>>) returns ($items: Map<String, List<int>>)
                end
                query choices($items: Set<String>) returns ($items: Set<String>)
                end
            )");
            auto items = std::make_shared<ValueMap>();
            items->entries.emplace(std::string("selected"), make_typed_list({int64_t{7}}));
            auto result = session->execute_query("values", {ConstraintValue{items}});
            check(result.success());
            check_equal(result.size(), 1u);

            auto bad_key = std::make_shared<ValueMap>();
            bad_key->entries.emplace(int64_t{1}, make_typed_list({int64_t{7}}));
            auto wrong_key = session->execute_query("values", {ConstraintValue{bad_key}});
            check(!wrong_key.success());
            check(wrong_key.error_message().find("Map key [0]") != std::string::npos);

            auto bad_list = std::make_shared<ValueMap>();
            bad_list->entries.emplace(std::string("selected"), make_typed_list({std::string("seven")}));
            auto wrong_item = session->execute_query("values", {ConstraintValue{bad_list}});
            check(!wrong_item.success());
            check(wrong_item.error_message().find("Map value [0] - List element [0]") != std::string::npos);

            auto options = std::make_shared<ValueSet>();
            options->values.insert(int64_t{1});
            check(!session->execute_query("choices", {ConstraintValue{options}}).success());
        }

        it("returns typed collected results and checks their use in queries") {
            auto session = build_session(R"(
                declare Order amount: int end
                declare CollectOrders minAmount: int end
                query orders($minimum: int) returns ($orders: List<Order>)
                    $orders: List<Order>() from collect(Order(amount >= $minimum))
                end
                rule "Collect by request" when
                    $request: CollectOrders()
                    $batch: List<Order>(result.size > 0) from collect(Order(amount >= $request.minAmount))
                then
                end
            )");
            auto* request = session->create_fact("CollectOrders");
            request->fields["minAmount"] = int64_t{5};
            session->add_fact(request);

            auto* order = session->create_fact("Order");
            order->fields["amount"] = int64_t{6};
            session->add_fact(order);
            auto batch = session->execute_query("orders", {ConstraintValue{int64_t{5}}});
            check(batch.success());
            check_equal(batch.size(), 1u);
            auto value = batch.single().getValue("$orders");
            check(value.has_value());
            check(std::holds_alternative<FactList>(value.value()));
            auto const& entries = std::get<FactList>(value.value()).facts;
            check_equal(entries.size(), 1u);
            check(entries.at(0) == order);
            check_equal(session->fire_all_rules(), 1);

            session->retract_fact(order);
            auto empty = session->execute_query("orders", {ConstraintValue{int64_t{5}}});
            check(empty.success());
            check_equal(empty.size(), 1u);
            check(std::get<FactList>(empty.single().getValue("$orders").value()).facts.empty());
        }

        it("rejects incompatible collect and query collection declarations") {
            auto rejects = [&](std::string const& body, std::string_view message) {
                ParsingResult result;
                auto parsed = try_parse_drl(
                    "declare Order amount: int end\n"
                    "declare Customer number: int end\n"
                    "declare Payload items: List<String> end\n" + body, result);
                check(!parsed);
                check(std::any_of(result.errors.begin(), result.errors.end(), [message](auto const& error) {
                    return error.message.find(message) != std::string::npos;
                }));
            };
            rejects(R"(
                query wrong() returns ($items: List<Customer>)
                    $items: List<Customer>() from collect(Order())
                end
            )", "must match the declared List element type");
            rejects(R"(
                query wrong() returns ($items: List<Customer>)
                    $items: List<Order>() from collect(Order())
                end
            )", "Incompatible query return type");
            rejects(R"(
                query takes($items: List<int>) returns ($items: List<int>)
                end
                rule "wrong argument" when
                    $input: Payload()
                    query takes($input.items) into ($values)
                then
                end
            )", "Incompatible query argument type");
        }

        it("runs parameterized rule-side query call orchestration") {
            auto session = build_session(R"(
                declare Customer
                    id: int
                end
                declare Order
                    customerId: int
                end
                query findOrders($c: Customer) returns ($o: Order)
                    $o : Order(customerId == $c.id)
                end
                rule "Parameterized Query Call Rule"
                when
                    $c : Customer()
                    query findOrders($c) into ($o)
                then
                end
            )");
            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = int64_t(7);
            session->add_fact(customer);
            check(session->fire_all_rules() == 0);

            auto unrelated_order = std::make_shared<Fact>();
            unrelated_order->type = "Order";
            unrelated_order->fields["customerId"] = int64_t(9);
            session->add_fact(unrelated_order);
            check(session->fire_all_rules() == 0);

            auto order = std::make_shared<Fact>();
            order->type = "Order";
            order->fields["customerId"] = int64_t(7);
            session->add_fact(order);
            check(session->fire_all_rules() == 1);
        }

        it("uses caller declaration projections across different OR branch token orders") {
            auto session = build_session(R"(
                declare Customer id: long end
                declare Order customerId: long end
                declare Gate mode: long end
                declare Result customerId: long mode: long end
                query Orders($customer: Customer) returns ($order: Order)
                    $order: Order(customerId == $customer.id)
                end
                query Results() returns ($r: Result) $r: Result() end
                rule "QueryBranchSlots" when
                    $c: Customer()
                    $g: Gate(mode == 1)
                    query Orders($c) into ($order)
                or
                    $g: Gate(mode == 2)
                    $c: Customer()
                    query Orders($c) into ($order)
                then
                    insert Result {customerId = $order.customerId, mode = $g.mode}
                end
            )");
            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = int64_t{7};
            session->add_fact(customer);
            auto order = std::make_shared<Fact>();
            order->type = "Order";
            order->fields["customerId"] = int64_t{7};
            session->add_fact(order);
            for (int64_t mode : {1, 2}) {
                auto gate = std::make_shared<Fact>();
                gate->type = "Gate";
                gate->fields["mode"] = mode;
                session->add_fact(gate);
            }
            check_equal(session->fire_all_rules(), 2);
            auto results = session->execute_query("Results");
            check_equal(results.size(), 2u);
            int64_t mode_sum = 0;
            for (auto row : results) {
                auto const id = row.getFieldAs<int64_t>("$r", "customerId");
                auto const mode = row.getFieldAs<int64_t>("$r", "mode");
                check(id.has_value() && *id == 7);
                check(mode.has_value());
                if (mode) mode_sum += *mode;
            }
            check_equal(mode_sum, int64_t{3});
        }

        it("projects rule-side query result bindings into C++ RHS") {
            auto session = build_session(R"(
                declare Customer
                    id: int
                end
                declare Order
                    customerId: int
                end
                declare Result
                    customerId: int
                end
                query findOrders($c: Customer) returns ($o: Order)
                    $o : Order(customerId == $c.id)
                end
                query findResults() returns ($r: Result)
                    $r : Result()
                end
                rule "Projected Query Call RHS Rule"
                when
                    $c : Customer()
                    query findOrders($c) into ($o)
                then
                    insert Result { customerId = $o.customerId }
                end
            )");
            check(session->get_knowledge_base()->rhs_backend_summary().compiled_rule_count == 1);
            check(session->get_knowledge_base()->rhs_backend_summary().command_count == 1);

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = int64_t(7);

            auto matching_order_one = std::make_shared<Fact>();
            matching_order_one->type = "Order";
            matching_order_one->fields["customerId"] = int64_t(7);

            auto matching_order_two = std::make_shared<Fact>();
            matching_order_two->type = "Order";
            matching_order_two->fields["customerId"] = int64_t(7);

            auto unrelated_order = std::make_shared<Fact>();
            unrelated_order->type = "Order";
            unrelated_order->fields["customerId"] = int64_t(9);

            session->add_fact(customer);
            session->add_fact(matching_order_one);
            session->add_fact(matching_order_two);
            session->add_fact(unrelated_order);

            rulesforge::rhs_prof::reset_stats();
            check(session->fire_all_rules() == 2);
            auto stats = rulesforge::rhs_prof::get_stats();
            check(stats.cpp_action_plan_exec_count == 2);
            check(stats.cpp_action_plan_error_count == 0);

            auto results = session->execute_query("findResults");
            check(results.success());
            check(results.size() == 2);
            for (auto row : results) {
                auto result_fact = row.get("$r");
                check(result_fact.has_value());
                check(*result_fact != nullptr);
                auto customer_id = (*result_fact)->get_field("customerId");
                check(customer_id.has_value());
                check(std::holds_alternative<int64_t>(*customer_id));
                check(std::get<int64_t>(*customer_id) == 7);
            }
        }
    }

    group("Alpha modify propagation") {
        it("does not let unrelated field updates bypass alpha constraints") {
            auto session = build_session(R"(
                declare Order
                    quantity: int
                    unitPrice: double
                    finalPrice: double
                end

                rule "No Discount"
                    no-loop
                when
                    $order : Order(quantity >= 1 && quantity <= 2 && finalPrice <= 0.01)
                then
                    update $order { finalPrice = $order.quantity * $order.unitPrice }
                end

                rule "Round Down Payment"
                    salience -10
                    no-loop
                when
                    $order : Order(quantity > 2 && finalPrice > 0.01)
                then
                    update $order { finalPrice = floor($order.finalPrice) }
                end
            )");

            auto order = std::make_shared<Fact>();
            order->type = "Order";
            order->fields["quantity"] = static_cast<int64_t>(1);
            order->fields["unitPrice"] = 25.99;
            order->fields["finalPrice"] = 0.01;

            session->add_fact(order);

            check(session->fire_all_rules() == 1);
            check(std::holds_alternative<double>(order->fields["finalPrice"]));
            check(std::abs(std::get<double>(order->fields["finalPrice"]) - 25.99) < 0.0001);
        }

        it("reevaluates numeric expression constraints on modify paths") {
            auto session = build_session(R"(
                declare Order
                    quantity: int
                    unitPrice: double
                    finalPrice: double
                    note: String
                end

                rule "Touch Matching Order"
                when
                    $order : Order(finalPrice <= ($quantity * $unitPrice))
                then
                end
            )");

            auto order = std::make_shared<Fact>();
            order->type = "Order";
            order->fields["quantity"] = int64_t(2);
            order->fields["unitPrice"] = 10.0;
            order->fields["finalPrice"] = 25.0;
            order->fields["note"] = "initial";

            session->add_fact(order);
            check(session->fire_all_rules() == 0);

            session->update_fact(order.get(), [](Fact& fact) {
                fact.fields["finalPrice"] = 20.0;
            });

            check(session->fire_all_rules() == 1);
        }

    }

    group("'not' Pattern") {
        it("reindexes equality not matches after modify and retract") {
            auto session = build_session(R"(
                declare Customer id:int end
                declare Block customerId:int end
                rule "Available"
                when
                    $customer : Customer($id : id)
                    not (Block(customerId == $id))
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = int64_t(1);
            session->add_fact(customer);
            check(session->fire_all_rules() == 1);

            auto block = std::make_shared<Fact>();
            block->type = "Block";
            block->fields["customerId"] = int64_t(1);
            session->add_fact(block);
            check(session->fire_all_rules() == 0);

            session->update_fact(block.get(), [](Fact& fact) {
                fact.fields["customerId"] = int64_t(2);
            });
            check(session->fire_all_rules() == 1);

            session->update_fact(block.get(), [](Fact& fact) {
                fact.fields["customerId"] = int64_t(1);
            });
            check(session->fire_all_rules() == 0);

            session->retract_fact(block);
            check(session->fire_all_rules() == 1);
        }

        it("reindexes equality exists matches after modify and retract") {
            auto session = build_session(R"(
                declare Customer id:int end
                declare Block customerId:int end
                rule "Blocked"
                when
                    $customer : Customer($id : id)
                    exists (Block(customerId == $id))
                then
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = int64_t(1);
            session->add_fact(customer);
            check(session->fire_all_rules() == 0);

            auto block = std::make_shared<Fact>();
            block->type = "Block";
            block->fields["customerId"] = int64_t(1);
            session->add_fact(block);
            check(session->fire_all_rules() == 1);

            session->update_fact(block.get(), [](Fact& fact) {
                fact.fields["customerId"] = int64_t(2);
            });
            check(session->fire_all_rules() == 0);

            session->update_fact(block.get(), [](Fact& fact) {
                fact.fields["customerId"] = int64_t(1);
            });
            check(session->fire_all_rules() == 1);

            session->retract_fact(block);
            check(session->fire_all_rules() == 0);
        }
    }

    group("Salience") {
        it("respects rule salience order") {
            auto session = build_session(R"(
                declare Trigger end
                declare Result name:String end
                rule "High Salience" salience 10 when Trigger() then
                    insert Result { name = "High" }
                end
                rule "Low Salience" salience 5 when Trigger() then
                    insert Result { name = "Low" }
                end
            )");

            auto fact = std::make_shared<Fact>();
            fact->type = "Trigger";
            session->add_fact(fact);
            int fired = session->fire_all_rules();

            check(fired == 2);
            check(session->get_fact_count() == 3);
        }
    }

    group("Logical Insertions (TMS)") {
        it("retracts logical facts when support is removed") {
            auto session = build_session(R"(
                declare Alarm reason:String end
                declare Fire active:bool end
                rule "Sound Alarm on Fire"
                when
                    $f : Fire(active == true)
                then
                    insertLogical Alarm { reason = "fire" }
                end
            )");

            auto fire_fact = std::make_shared<Fact>(Fact{.id = 0, .type = "Fire", .fields = {{"active", true}}});
            session->add_fact(fire_fact);
            session->fire_all_rules();

            check(session->get_fact_count() == 2);

            session->retract_fact(fire_fact);
            check(session->get_fact_count() == 0);
        }
    }

    group("'or' Condition") {
        it("fires due to Gold status") {
            auto session = build_session(R"(
                declare Customer
                    id : int
                    status : String
                end
                declare Order
                    customerId : int
                    amount : double
                end
                declare PremiumCustomer
                    id : int
                end

                rule "Identify Premium Customers"
                when
                    $c1 : Customer( status == "Gold" )
                    or
                    $c2 : Customer( $id : id )
                    Order( customerId == $id && amount > 500.0 )
                then
                    insert PremiumCustomer { }
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = (int64_t)1;
            customer->fields["status"] = "Gold";

            session->add_fact(customer);
            check(session->fire_all_rules() == 1);
            check(session->get_fact_count() == 2);
        }

        it("fires due to high-value order") {
            auto session = build_session(R"(
                declare Customer
                    id : int
                    status : String
                end
                declare Order
                    customerId : int
                    amount : double
                end
                declare PremiumCustomer
                    id : int
                end

                rule "Identify Premium Customers"
                when
                    $c1 : Customer( status == "Gold" )
                    or
                    $c2 : Customer( $id : id )
                    Order( customerId == $id && amount > 500.0 )
                then
                    insert PremiumCustomer { }
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = (int64_t)2;
            customer->fields["status"] = "Silver";

            auto order = std::make_shared<Fact>();
            order->type = "Order";
            order->fields["customerId"] = (int64_t)2;
            order->fields["amount"] = 600.0;

            session->add_fact(customer);
            session->add_fact(order);
            check(session->fire_all_rules() == 1);
            check(session->get_fact_count() == 3);
        }

        it("does not fire for non-premium") {
            auto session = build_session(R"(
                declare Customer
                    id : int
                    status : String
                end
                declare Order
                    customerId : int
                    amount : double
                end
                declare PremiumCustomer
                    id : int
                end

                rule "Identify Premium Customers"
                when
                    $c1 : Customer( status == "Gold" )
                    or
                    $c2 : Customer( $id : id )
                    Order( customerId == $id && amount > 500.0 )
                then
                    insert PremiumCustomer { }
                end
            )");

            auto customer = std::make_shared<Fact>();
            customer->type = "Customer";
            customer->fields["id"] = (int64_t)3;
            customer->fields["status"] = "Bronze";

            auto order = std::make_shared<Fact>();
            order->type = "Order";
            order->fields["customerId"] = (int64_t)3;
            order->fields["amount"] = 100.0;

            session->add_fact(customer);
            session->add_fact(order);
            check(session->fire_all_rules() == 0);
            check(session->get_fact_count() == 2);
        }
    }
}
}
