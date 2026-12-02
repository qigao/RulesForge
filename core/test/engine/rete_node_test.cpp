#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/query_result.hpp"
#include "runtime/stateful_session.hpp"
#include "rete/compiler/compiled_network.hpp"
#include "test_helpers.hpp"
#include "tinytest.hpp"

using namespace rulesforge;

struct QueryTestFixture {
    std::shared_ptr<KnowledgeBase> kb;
    std::unique_ptr<StatefulSession> session;
    std::vector<std::shared_ptr<Fact>> facts_;  // keep facts alive

    void build(std::string const& drl) {
        ParsingResult result;
        kb = build_knowledge_base(drl, result);
        if (!result.success) throw_parse_failure(result);
        if (!kb) { throw std::runtime_error("KnowledgeBase is null"); }
        session = kb->create_session();
        if (!session) { throw std::runtime_error("Session is null"); }
    }

    std::shared_ptr<Fact> createFact(std::string const& type, std::initializer_list<std::pair<std::string, ConstraintValue>> fields) {
        auto fact = std::make_shared<Fact>();
        fact->type = type;
        for (auto const& [k, v] : fields) {
            fact->fields[k] = v;
        }
        session->add_fact(fact);
        facts_.push_back(fact);
        return fact;
    }
};

suite("Bit predicates") {
    it("matches all bits in a non-zero uint64 mask") {
        QueryTestFixture fixture;
        fixture.build(R"(
            declare Event flags: UInt64 end
            query flagged() returns ($event: Event)
                $event: Event(has_flag(flags, 2))
            end
        )");

        fixture.createFact("Event", {{"flags", uint64_t{6}}});
        fixture.createFact("Event", {{"flags", uint64_t{4}}});
        auto results = fixture.session->execute_query("flagged", {});
        check_equal(results.size(), 1);
    }
}

suite("Collection predicates") {
    it("matches typed collection elements and map keys in literal and correlated RETE predicates") {
        QueryTestFixture fixture;
        fixture.build(R"(
            declare Bag id: long names: List<String> counts: Set<int> lookup: Map<String, int> end
            declare Probe label: String amount: int end
            query ListContains() returns ($b: Bag) $b: Bag(names contains "a") end
            query SetContains() returns ($b: Bag) $b: Bag(counts contains 3) end
            query MapKey() returns ($b: Bag) $b: Bag(lookup containsKey "a") end
            query ListAbsent() returns ($b: Bag) $b: Bag(names not contains "a") end
            query SetAbsent() returns ($b: Bag) $b: Bag(counts not contains 3) end
            query KeyAbsent() returns ($b: Bag) $b: Bag(lookup not containsKey "a") end
            query Member() returns ($b: Bag, $p: Probe) $b: Bag(id == 1) $p: Probe(label memberOf $b.names) end
            query NotMember() returns ($b: Bag, $p: Probe) $b: Bag(id == 1) $p: Probe(amount not memberOf $b.counts) end
            query BoundKey() returns ($p: Probe, $b: Bag) $p: Probe(amount == 3) $b: Bag(lookup containsKey $p.label) end
        )");

        auto names = std::make_shared<TypedList>();
        names->values.emplace_back(std::string("a"));
        auto counts = std::make_shared<ValueSet>();
        counts->values.insert(int64_t{3});
        auto lookup = std::make_shared<ValueMap>();
        lookup->entries.emplace(std::string("a"), int64_t{9});
        auto populated = fixture.createFact("Bag", {{"id", int64_t{1}}, {"names", names},
            {"counts", counts}, {"lookup", lookup}});
        auto empty = fixture.createFact("Bag", {{"id", int64_t{2}},
            {"names", std::make_shared<TypedList>()}, {"counts", std::make_shared<ValueSet>()},
            {"lookup", std::make_shared<ValueMap>()}});
        fixture.createFact("Bag", {{"id", int64_t{3}}}); // Missing collections do not match negation.
        auto matching = fixture.createFact("Probe", {{"label", std::string("a")}, {"amount", int64_t{3}}});
        auto other = fixture.createFact("Probe", {{"label", std::string("b")}, {"amount", int64_t{4}}});

        auto expect_row = [&](char const* name, char const* binding, Fact const& expected) {
            auto result = fixture.session->execute_query(name);
            check(result.success());
            check(result.size() == 1u);
            if (result.size() == 1u) {
                auto value = result.single().get(binding);
                check(value.has_value());
                if (value) check((*value)->id == expected.id);
            }
        };
        for (auto name : {"ListContains", "SetContains", "MapKey", "BoundKey"})
            expect_row(name, "$b", *populated);
        for (auto name : {"ListAbsent", "SetAbsent", "KeyAbsent"})
            expect_row(name, "$b", *empty);
        expect_row("Member", "$p", *matching);
        expect_row("NotMember", "$p", *other);

        fixture.session->update_fact(populated.get(), [](Fact& fact) {
            fact.fields["names"] = std::make_shared<TypedList>();
        });
        check(fixture.session->execute_query("ListContains").empty());
        check(fixture.session->execute_query("Member").empty());
        check(fixture.session->execute_query("ListAbsent").size() == 2u);
    }
}

suite("Query Terminal Node") {
    it("shares equivalent physical joins and separates different alias paths despite identical names") {
        QueryTestFixture fixture;
        fixture.build(R"(
            declare Source first: long second: long end
            declare Item key: long end
            query First() returns ($s: Source, $i: Item) $s: Source($v: first) $i: Item(key == $v) end
            query Shared() returns ($s: Source, $i: Item) $s: Source($v: first) $i: Item(key == $v) end
            query Second() returns ($s: Source, $i: Item) $s: Source($v: second) $i: Item(key == $v) end
        )");
        size_t joins = 0;
        for (auto const& node : fixture.kb->network().all_nodes)
            if (node->kind == NodeKind::HashedJoin) ++joins;
        check_equal(joins, size_t{2});

        fixture.createFact("Source", {{"first", int64_t{7}}, {"second", int64_t{9}}});
        fixture.createFact("Item", {{"key", int64_t{7}}});
        fixture.createFact("Item", {{"key", int64_t{9}}});
        for (auto const* name : {"First", "Shared", "Second"}) {
            auto rows = fixture.session->execute_query(name);
            check_equal(rows.size(), 1u);
            if (rows.size() == 1u) {
                auto const key = rows.single().getFieldAs<int64_t>("$i", "key");
                check(key.has_value());
                if (key) check_equal(*key, std::string_view(name) == "Second" ? int64_t{9} : int64_t{7});
            }
        }
    }

    group("Non-Parameterized (Live) Queries") {
        it("returns no results initially") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Item name: String end
                query all_items() returns ($i: Item) $i: Item() end
            )");

            QueryResult results = fixture.session->execute_query("all_items");
            check(results.empty());
        }

        it("finds facts after insertion") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Item name: String end
                query all_items() returns ($i: Item) $i: Item() end
            )");

            fixture.createFact("Item", {{"name", "Book"}});
            fixture.createFact("Item", {{"name", "Pen"}});

            QueryResult results = fixture.session->execute_query("all_items");
            check(results.size() == 2);
        }

        it("updates results after retraction") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Item name: String end
                query all_items() returns ($i: Item) $i: Item() end
            )");

            auto item1 = fixture.createFact("Item", {{"name", "Book"}});
            auto item2 = fixture.createFact("Item", {{"name", "Pen"}});

            fixture.session->retract_fact(item1);
            QueryResult results = fixture.session->execute_query("all_items");
            check(results.size() == 1);

            auto name = results.single().getFieldAs<std::string>("$i", "name");
            check(name.has_value());
            check(name.value() == "Pen");
        }
    }

    group("Parameterized with empty body") {
        it("finds the input parameter") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Item name: String end
                query get_item_with_empty_body($i: Item) returns ($i: Item) end
            )");

            auto itemA = std::make_shared<Fact>();
            itemA->type = "Item";
            itemA->id = 999;
            itemA->fields["name"] = "Apple";
            fixture.session->add_fact(itemA);

            QueryResult results = fixture.session->execute_query("get_item_with_empty_body", {itemA.get()});
            check(results.size() == 1);
            auto row = results.single();
            check(row.get("$i").has_value());
            check(row.get("$i").value()->id == itemA->id);
        }
    }

    group("Parameterized with a join") {
        it("finds orders for customer with multiple orders") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Customer id: int, name: String end
                declare Order customerId: int, product: String end
                query find_orders_for_customer($c: Customer) returns ($c: Customer, $o: Order)
                    $o: Order(customerId == $c.id)
                end
            )");

            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Laptop"}});
            fixture.createFact("Order", {{"customerId", (int64_t)202}, {"product", "Mouse"}});
            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Keyboard"}});

            auto cust1_arg = std::make_shared<Fact>();
            cust1_arg->type = "Customer";
            cust1_arg->fields = {{"id", (int64_t)101}, {"name", "Alice"}};
            fixture.session->add_fact(cust1_arg);

            QueryResult results = fixture.session->execute_query("find_orders_for_customer", {cust1_arg.get()});
            check(results.size() == 2);

            for (auto const& row : results) {
                check(row.get("$c").has_value());
                check(row.get("$o").has_value());
            }

            std::vector<std::string> products = results.getColumnFieldAs<std::string>("$o", "product");
            bool has_laptop = std::find(products.begin(), products.end(), "Laptop") != products.end();
            bool has_keyboard = std::find(products.begin(), products.end(), "Keyboard") != products.end();
            check(has_laptop);
            check(has_keyboard);
        }

        it("finds single order for customer") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Customer id: int, name: String end
                declare Order customerId: int, product: String end
                query find_orders_for_customer($c: Customer) returns ($c: Customer, $o: Order)
                    $o: Order(customerId == $c.id)
                end
            )");

            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Laptop"}});
            auto order2 = fixture.createFact("Order", {{"customerId", (int64_t)202}, {"product", "Mouse"}});
            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Keyboard"}});

            auto cust2_arg = std::make_shared<Fact>();
            cust2_arg->type = "Customer";
            cust2_arg->fields = {{"id", (int64_t)202}, {"name", "Bob"}};
            fixture.session->add_fact(cust2_arg);

            QueryResult results = fixture.session->execute_query("find_orders_for_customer", {cust2_arg.get()});
            check(results.size() == 1);

            auto fact_opt = results.single().get("$o");
            check(fact_opt.has_value());
            check((*fact_opt)->id == order2->id);
        }

        it("returns empty for customer with no orders") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Customer id: int, name: String end
                declare Order customerId: int, product: String end
                query find_orders_for_customer($c: Customer) returns ($c: Customer, $o: Order)
                    $o: Order(customerId == $c.id)
                end
            )");

            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Laptop"}});

            auto cust3_arg = std::make_shared<Fact>();
            cust3_arg->type = "Customer";
            cust3_arg->fields = {{"id", (int64_t)303}, {"name", "Charlie"}};
            fixture.session->add_fact(cust3_arg);

            QueryResult results = fixture.session->execute_query("find_orders_for_customer", {cust3_arg.get()});
            check(results.empty());
        }
    }
}
