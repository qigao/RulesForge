#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"
#include "test_helpers.hpp"
#include "tinytest.hpp"


using namespace rulesforge;

struct WindowTestFixture {
    std::shared_ptr<KnowledgeBase> kb;

    WindowTestFixture(std::string const& rules) {
        ParsingResult result;
        kb = build_knowledge_base(rules, result);
        if (!result.success) throw_parse_failure(result);
        if (!kb) { throw std::runtime_error("KnowledgeBase is null"); }
    }

    std::shared_ptr<Fact> create_event(int64_t id, int64_t value, int64_t timestamp = 0) {
        auto event = std::make_shared<Fact>();
        event->type = "Event";
        event->fields["id"] = id;
        event->fields["value"] = value;
        if (timestamp > 0) {
            event->fields["timestamp"] = timestamp;
        }
        return event;
    }
};

suite("Engine Sliding Window") {
    group("Length Window") {
        it("evicts oldest facts when length is exceeded") {
            std::string const drl = R"(
                package test.sliding.len
                declare Event id: long, value: long, timestamp: long end
                declare CountResult result: double end
                declare Result count: double end
                rule "Test Length Window"
                when
                    $c : CountResult() from accumulate( Event() over window:length(3), count() )
                then
                    insert Result { count = $c.result }
                end

                query GetResults() returns ($r: Result)
                    $r : Result()
                end
            )";
            WindowTestFixture fixture(drl);
            auto session = fixture.kb->create_session();
            
            // Insert 5 events. The window length is 3. 
            // So only the last 3 should remain in the window.
            session->add_fact(fixture.create_event(1, 10));
            session->add_fact(fixture.create_event(2, 20));
            session->add_fact(fixture.create_event(3, 30));
            session->add_fact(fixture.create_event(4, 40));
            session->add_fact(fixture.create_event(5, 50));

            int fired = session->fire_all_rules();
            
            // The constraint $c : count($e) ... will recalculate count properties on every insert/retract
            // So Result might be inserted multiple times or we can just query the resulting facts
            // Better to check if there is a Result fact with count == 3
            
            bool found_3 = false;
            auto results = session->execute_query("GetResults");
            for (auto const& row : results) {
                auto cnt = row.getFieldAs<int64_t>("r", "count");
                if (cnt && *cnt == 3) {
                    found_3 = true;
                }
            }
            check(found_3);
            check(fired >= 1);
        }
    }
    
    group("Time Window") {
        it("uses the caller's watermark and excludes the lower endpoint") {
            std::string const drl = R"(
                package test.sliding.time
                declare Event id: long, value: long, timestamp: long end
                declare CountResult result: double end
                declare Result count: double end
                rule "Test Time Window"
                when
                    $c : CountResult(result > 0) from accumulate( Event() over window:time(50ms), count() )
                then
                    insertLogical Result { count = $c.result }
                end

                query GetResults() returns ($r: Result)
                    $r : Result()
                end
            )";
            WindowTestFixture fixture(drl);
            auto session = fixture.kb->create_session();
            
            check_equal(session->advance_event_time(100), 0u);
            session->add_fact(fixture.create_event(1, 10, 50));
            session->add_fact(fixture.create_event(2, 20, 100));
            session->add_fact(fixture.create_event(3, 30, 101));
            check_equal(session->fire_all_rules(), 1);
            auto current = session->execute_query("GetResults");
            check_equal(current.size(), 1u);
            check_equal(current.single().getFieldAs<int64_t>("r", "count").value(), 1);

            check_equal(session->advance_event_time(101), 0u);
            check_equal(session->fire_all_rules(), 1);
            auto expanded = session->execute_query("GetResults");
            check_equal(expanded.size(), 1u);
            check_equal(expanded.single().getFieldAs<int64_t>("r", "count").value(), 2);

            check_equal(session->advance_event_time(151), 2u);
            check_equal(session->fire_all_rules(), 0);
            check(session->execute_query("GetResults").empty());
        }
    }
}
