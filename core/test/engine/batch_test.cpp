#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"
#include "tinytest.hpp"

#include <chrono>
#include <limits>
#include <vector>
#include <iostream>

std::unique_ptr<StatefulSession> create_test_session() {
    std::string drl = R"(
        declare Person
            name: String
            age: int
            salary: double
        end
        declare HighEarner
            name: String
        end
        rule "Find High Earners"
        when
            $p : Person(age > 25 && salary > 50000.0)
        then
            insert HighEarner { name = $p.name }
        end
    )";

    ParsingResult result;
    auto kb = build_knowledge_base(drl, result);
    if (!result.success || !kb) { throw std::runtime_error("Failed to build knowledge base"); }
    return kb->create_session();
}

std::vector<std::shared_ptr<Fact>> create_test_facts(int count) {
    std::vector<std::shared_ptr<Fact>> facts;
    facts.reserve(count);

    for (int i = 0; i < count; ++i) {
        auto fact = std::make_shared<Fact>();
        fact->type = "Person";
        fact->fields["name"] = "Person" + std::to_string(i);
        fact->fields["age"] = (int64_t)(25 + i % 40);
        fact->fields["salary"] = 55000.0 + (i % 50000);
        facts.push_back(fact);
    }

    return facts;
}

suite("Performance: Batch Operations") {
    group("Batch vs Single Operations") {
        it("handles single fact operations") {
            constexpr int FACT_COUNT = 1000;

            auto session = create_test_session();
            auto facts = create_test_facts(FACT_COUNT);

            auto start = std::chrono::high_resolution_clock::now();

            for (auto& fact : facts) {
                session->add_fact(fact);
            }

            auto end = std::chrono::high_resolution_clock::now();
            auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - start);

            int fired = session->fire_all_rules();

            std::cout << "Single operations: " << FACT_COUNT << " facts in "
                      << duration.count() << " μs (" << fired << " rules fired)" << std::endl;

            check(session->get_fact_count() > FACT_COUNT);
            check(fired > 0);
        }

        it("handles batch operations") {
            constexpr int FACT_COUNT = 1000;

            auto session = create_test_session();
            auto facts = create_test_facts(FACT_COUNT);

            auto start = std::chrono::high_resolution_clock::now();

            session->add_facts(facts);

            auto end = std::chrono::high_resolution_clock::now();
            auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - start);

            int fired = session->fire_all_rules();

            std::cout << "Batch operations: " << FACT_COUNT << " facts in "
                      << duration.count() << " μs (" << fired << " rules fired)" << std::endl;

            check(session->get_fact_count() > FACT_COUNT);
            check(fired > 0);
        }
    }

    group("Large Batch Operations") {
        it("handles large batch") {
            constexpr int LARGE_COUNT = 10000;

            auto session = create_test_session();
            auto facts = create_test_facts(LARGE_COUNT);

            auto start = std::chrono::high_resolution_clock::now();
            session->add_facts(facts);
            auto end = std::chrono::high_resolution_clock::now();

            auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);

            int fired = session->fire_all_rules();

            std::cout << "Large batch: " << LARGE_COUNT << " facts in "
                      << duration.count() << " ms (" << fired << " rules fired)" << std::endl;

            check(session->get_fact_count() >= LARGE_COUNT);
            check(fired > 0);
        }
    }

    group("Batch Retraction") {
        it("handles batch retraction") {
            constexpr int COUNT = 500;

            auto session = create_test_session();
            auto facts = create_test_facts(COUNT);

            session->add_facts(facts);
            session->fire_all_rules();

            auto initial_count = session->get_fact_count();

            auto start = std::chrono::high_resolution_clock::now();
            session->retract_facts(facts);
            auto end = std::chrono::high_resolution_clock::now();

            auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - start);

            std::cout << "Batch retraction: " << COUNT << " facts in "
                      << duration.count() << " μs" << std::endl;

            check(session->get_fact_count() < initial_count);
        }
    }
}

namespace {
std::unique_ptr<StatefulSession> staged_plan_session(double margin) {
    ParsingResult parsed;
    auto kb = build_knowledge_base(R"(
        declare Request end
        declare Plan stage: String margin: double end
        declare Choice feasible: bool end
        rule "Score" salience 900
        when Request() $plan: Plan(stage == "NEW")
        then update $plan { stage = "SCORED" } end
        rule "Reject" salience 600
        when $plan: Plan(stage == "SCORED" && margin < 0.0)
        then update $plan { stage = "REJECTED" } end
        rule "Accept" salience 500
        when $plan: Plan(stage == "SCORED")
        then update $plan { stage = "ACCEPTED" } end
        rule "Select" salience 400
        when Request() Plan(stage == "ACCEPTED") not Choice()
        then insert Choice { feasible = true } end
        rule "Escalate" salience 400
        when Request() not Plan(stage == "ACCEPTED") not Choice()
        then insert Choice { feasible = false } end
        query Choices() returns ($row: Choice) $row: Choice() end
        query Accepted() returns ($row: Plan) $row: Plan(stage == "ACCEPTED") end
    )",parsed);
    if (!parsed.success || !kb) throw std::runtime_error("Cannot compile staged plan regression");
    auto session = kb->create_session();
    auto request = std::make_shared<Fact>(); request->type = "Request";
    auto plan = std::make_shared<Fact>(); plan->type = "Plan";
    plan->fields["stage"] = std::string("NEW"); plan->fields["margin"] = margin;
    session->add_fact(request); session->add_fact(plan);
    return session;
}
}

suite("Agenda selection after each RHS commit") {
    it("cancels an accepted activation when higher priority qualification rejects its plan") {
        auto session = staged_plan_session(-10);
        session->fire_all_rules(20);
        // An incorrectly detached Accept activation would overwrite REJECTED.
        check_equal(session->execute_query("Accepted").size(),0u);
        auto result = session->execute_query("Choices");
        check_equal(result.size(),1u);
        check_false((*result.begin()).getFieldAs<bool>("row","feasible").value());
    }
    it("runs newly enabled higher priority work before an already queued fallback") {
        auto session = staged_plan_session(10);
        session->fire_all_rules(20);
        auto result = session->execute_query("Choices");
        check_equal(result.size(),1u);
        check_true((*result.begin()).getFieldAs<bool>("row","feasible").value());
    }
    it("does not fire a detached negative match after its blocker was inserted") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Request end declare Blocker end declare Wrong end
            rule "Block" salience 900
            when Request() not Blocker() then insert Blocker {} end
            rule "Stale" salience 500
            when Request() not Blocker() then insert Wrong {} end
            query Wrong() returns ($row: Wrong) $row: Wrong() end
        )",parsed);
        check_true(parsed.success); check_not_null(kb.get());
        auto session = kb->create_session();
        auto request = std::make_shared<Fact>(); request->type = "Request";
        session->add_fact(request);
        session->fire_all_rules(10);
        check_equal(session->execute_query("Wrong").size(),0u);
    }
    it("delivers full batch to every sibling alpha branch without mutating shared input") {
        std::string drl = "declare Item value: int end\ndeclare Hit bucket: int end\n";
        for (int i = 0; i < 20; ++i) {
            drl += "rule \"Bucket_" + std::to_string(i) + "\" when Item(value >= "
                + std::to_string(i * 10) + " && value < " + std::to_string((i + 1) * 10)
                + ") then insert Hit { bucket = " + std::to_string(i) + " } end\n";
        }
        drl += "query Hits() returns ($h: Hit) $h: Hit() end\n";

        ParsingResult parsed;
        auto kb = build_knowledge_base(drl, parsed);
        check_true(parsed.success);
        check_not_null(kb.get());

        auto session = kb->create_session();
        std::vector<std::shared_ptr<Fact>> facts;
        facts.reserve(20);
        for (int i = 0; i < 20; ++i) {
            auto f = std::make_shared<Fact>();
            f->type = "Item";
            f->fields["value"] = static_cast<int64_t>(i * 10 + 5);
            facts.push_back(std::move(f));
        }
        session->add_facts(facts);
        int const fired = session->fire_all_rules();
        check_equal(fired, 20);
        check_equal(session->execute_query("Hits").size(), 20u);
    }
    it("inlines scalar f64 arithmetic predicates and preserves fail-fast type errors") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Order amount: double, base: double end
            declare Hit end
            rule "Expr" when Order(amount > ($base * 1.2)) then insert Hit {} end
            query Hits() returns ($h: Hit) $h: Hit() end
        )", parsed);
        check_true(parsed.success);
        check_not_null(kb.get());

        auto session = kb->create_session();
        auto pass_order = std::make_shared<Fact>();
        pass_order->type = "Order";
        pass_order->fields["amount"] = 130.0;
        pass_order->fields["base"] = 100.0;
        auto fail_order = std::make_shared<Fact>();
        fail_order->type = "Order";
        fail_order->fields["amount"] = 110.0;
        fail_order->fields["base"] = 100.0;
        auto missing_order = std::make_shared<Fact>();
        missing_order->type = "Order";
        missing_order->fields["amount"] = 200.0;

        session->add_facts({pass_order, fail_order, missing_order});
        check_equal(session->fire_all_rules(), 1);
        check_equal(session->execute_query("Hits").size(), 1u);

        auto bad_session = kb->create_session();
        auto bad_order = std::make_shared<Fact>();
        bad_order->type = "Order";
        bad_order->fields["amount"] = 200.0;
        bad_order->fields["base"] = std::string("not-a-number");
        bool threw = false;
        try {
            bad_session->add_fact(bad_order);
        } catch (std::invalid_argument const&) {
            threw = true;
        }
        check_true(threw);
    }
    it("routes equality and interval decision trees accurately for int64, double, modify, and retract") {
        std::string drl = "declare Evt code: int, score: double end\ndeclare Out tag: String end\n";
        for (int i = 0; i < 12; ++i) {
            drl += "rule \"Eq_" + std::to_string(i) + "\" when Evt(code == " + std::to_string(i * 10)
                + ") then insert Out { tag = \"eq_" + std::to_string(i) + "\" } end\n";
            drl += "rule \"Rng_" + std::to_string(i) + "\" when Evt(score >= " + std::to_string(i * 5)
                + " && score < " + std::to_string(i * 5 + 10)
                + ") then insert Out { tag = \"rng_" + std::to_string(i) + "\" } end\n";
        }
        drl += "query Outs() returns ($o: Out) $o: Out() end\n";

        ParsingResult parsed;
        auto kb = build_knowledge_base(drl, parsed);
        check_true(parsed.success);
        check_not_null(kb.get());

        auto session = kb->create_session();
        auto f1 = std::make_shared<Fact>();
        f1->type = "Evt";
        f1->fields["code"] = static_cast<int64_t>(50);   // matches Eq_5
        f1->fields["score"] = 12.5;                      // matches Rng_1 [5,15) and Rng_2 [10,20)
        auto f2 = std::make_shared<Fact>();
        f2->type = "Evt";
        f2->fields["code"] = 70.0;                       // exact double == 70 -> matches Eq_7
        f2->fields["score"] = std::numeric_limits<double>::quiet_NaN(); // matches 0 ranges
        auto f3 = std::make_shared<Fact>();
        f3->type = "Evt";
        f3->fields["code"] = 70.5;                       // fractional double -> matches 0 Eq rules
        f3->fields["score"] = static_cast<int64_t>(0);   // matches Rng_0 [0,10)

        session->add_facts({f1, f2, f3});
        // Retract f3 before firing: removes Rng_0 activation through direct terminal O(1) retract.
        session->retract_fact(f3.get());
        // Modify f1 code 50 -> 60 before firing: retracts Eq_5, asserts Eq_6, keeps Rng_1/Rng_2.
        session->update_fact(f1.get(), [](Fact& f) { f.fields["code"] = static_cast<int64_t>(60); });

        int const fired = session->fire_all_rules();
        check_equal(fired, 4); // Eq_6 + Rng_1 + Rng_2 (f1) + Eq_7 (f2)
        check_equal(session->execute_query("Outs").size(), 4u);
    }
}
