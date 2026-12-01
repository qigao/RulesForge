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
            query "flagged"
                $event: Event(has_flag(flags, 2))
            end
        )");

        fixture.createFact("Event", {{"flags", uint64_t{6}}});
        fixture.createFact("Event", {{"flags", uint64_t{4}}});
        auto results = fixture.session->execute_query("flagged", {});
        check_equal(results.size(), 1);
    }
}

suite("Query Terminal Node") {
    it("shares equivalent physical joins and separates different alias paths despite identical names") {
        QueryTestFixture fixture;
        fixture.build(R"(
            declare Source first: long second: long end
            declare Item key: long end
            query "First" $s: Source($v: first) $i: Item(key == $v) end
            query "Shared" $s: Source($v: first) $i: Item(key == $v) end
            query "Second" $s: Source($v: second) $i: Item(key == $v) end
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
                query "all-items" $i: Item() end
            )");

            QueryResult results = fixture.session->execute_query("all-items");
            check(results.empty());
        }

        it("finds facts after insertion") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Item name: String end
                query "all-items" $i: Item() end
            )");

            fixture.createFact("Item", {{"name", "Book"}});
            fixture.createFact("Item", {{"name", "Pen"}});

            QueryResult results = fixture.session->execute_query("all-items");
            check(results.size() == 2);
        }

        it("updates results after retraction") {
            QueryTestFixture fixture;
            fixture.build(R"(
                declare Item name: String end
                query "all-items" $i: Item() end
            )");

            auto item1 = fixture.createFact("Item", {{"name", "Book"}});
            auto item2 = fixture.createFact("Item", {{"name", "Pen"}});

            fixture.session->retract_fact(item1);
            QueryResult results = fixture.session->execute_query("all-items");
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
                query "get-item-with-empty-body"(Item $i) end
            )");

            auto itemA = std::make_shared<Fact>();
            itemA->type = "Item";
            itemA->id = 999;
            itemA->fields["name"] = "Apple";

            QueryResult results = fixture.session->execute_query("get-item-with-empty-body", {itemA.get()});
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
                query "find-orders-for-customer"(Customer $c)
                    $o: Order(customerId == $c.id)
                end
            )");

            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Laptop"}});
            fixture.createFact("Order", {{"customerId", (int64_t)202}, {"product", "Mouse"}});
            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Keyboard"}});

            auto cust1_arg = std::make_shared<Fact>();
            cust1_arg->type = "Customer";
            cust1_arg->fields = {{"id", (int64_t)101}, {"name", "Alice"}};

            QueryResult results = fixture.session->execute_query("find-orders-for-customer", {cust1_arg.get()});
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
                query "find-orders-for-customer"(Customer $c)
                    $o: Order(customerId == $c.id)
                end
            )");

            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Laptop"}});
            auto order2 = fixture.createFact("Order", {{"customerId", (int64_t)202}, {"product", "Mouse"}});
            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Keyboard"}});

            auto cust2_arg = std::make_shared<Fact>();
            cust2_arg->type = "Customer";
            cust2_arg->fields = {{"id", (int64_t)202}, {"name", "Bob"}};

            QueryResult results = fixture.session->execute_query("find-orders-for-customer", {cust2_arg.get()});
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
                query "find-orders-for-customer"(Customer $c)
                    $o: Order(customerId == $c.id)
                end
            )");

            fixture.createFact("Order", {{"customerId", (int64_t)101}, {"product", "Laptop"}});

            auto cust3_arg = std::make_shared<Fact>();
            cust3_arg->type = "Customer";
            cust3_arg->fields = {{"id", (int64_t)303}, {"name", "Charlie"}};

            QueryResult results = fixture.session->execute_query("find-orders-for-customer", {cust3_arg.get()});
            check(results.empty());
        }
    }
}
