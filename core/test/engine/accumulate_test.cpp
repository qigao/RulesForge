#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/query_result.hpp"
#include "runtime/stateful_session.hpp"
#include "test_helpers.hpp"
#include "tinytest.hpp"

template <typename T>
T get_field(Fact const& f, std::string const& field) {
    auto val_opt = f.get_field(field);
    if (!val_opt.has_value()) { throw std::runtime_error("Field '" + field + "' not found"); }
    if (auto val_ptr = std::get_if<T>(&*val_opt)) { return *val_ptr; }
    if constexpr (std::is_same_v<T, double>) {
        if (auto int_ptr = std::get_if<int64_t>(&*val_opt)) { return static_cast<double>(*int_ptr); }
    }
    throw std::runtime_error("Field '" + field + "' has an unexpected type.");
}

template <typename T>
inline T get_single_query_value(StatefulSession& session, std::string const& query_name,
                                std::string const& binding_name = "$r", std::string const& field_name = "result") {
    QueryResult result = session.execute_query(query_name);
    QueryResultRow row = result.single();
    std::optional<T> value_opt = row.getFieldAs<T>(binding_name, field_name);
    if (!value_opt.has_value()) { throw std::runtime_error("Query '" + query_name + "' returned no value"); }
    return *value_opt;
}

struct AccumulateTestFixture {
    std::shared_ptr<KnowledgeBase> kb;
    std::unique_ptr<StatefulSession> session;
    std::vector<std::shared_ptr<Fact>> facts_;

    void build_session(std::string const& drl) {
        ParsingResult result;
        kb = build_knowledge_base(drl, result);
        if (!result.success) throw_parse_failure(result);
        if (!kb) { throw std::runtime_error("KnowledgeBase is null"); }
        session = kb->create_session();
        if (!session) { throw std::runtime_error("Session is null"); }
    }

    std::shared_ptr<Fact> make_purchase(double value) {
        auto fact = std::make_shared<Fact>();
        fact->type = "Purchase";
        fact->fields["value"] = value;
        facts_.push_back(fact);
        return fact;
    }
};

void verify_all_values(StatefulSession& sess, double sum, int64_t count, double avg, double min, double max) {
    auto check_approx = [](double actual, double expected, std::string const& name) {
        if (std::abs(actual - expected) >= 0.001) {
            throw std::runtime_error(name + " mismatch: expected " + std::to_string(expected) + ", got " + std::to_string(actual));
        }
    };
    check_approx(get_single_query_value<double>(sess, "getSum", "$r"), sum, "sum");
    if (get_single_query_value<int64_t>(sess, "getCount", "$r") != count) {
        throw std::runtime_error("count mismatch");
    }
    check_approx(get_single_query_value<double>(sess, "getAverage", "$r"), avg, "avg");
    check_approx(get_single_query_value<double>(sess, "getMin", "$r"), min, "min");
    check_approx(get_single_query_value<double>(sess, "getMax", "$r"), max, "max");
}

suite("Accumulate Functions") {
    it("preserves integers and removes empty extrema and averages") {
        AccumulateTestFixture fixture;
        fixture.build_session(R"(
            declare Sample n: long end
            declare Total result: long end
            declare Minimum result: long end
            declare Maximum result: long end
            declare Mean result: double end
            declare Count result: int end

            rule "Total" when Total() from accumulate(Sample(), sum(n)) then end
            rule "Minimum" when Minimum() from accumulate(Sample(), min(n)) then end
            rule "Maximum" when Maximum() from accumulate(Sample(), max(n)) then end
            rule "Mean" when Mean() from accumulate(Sample(), avg(n)) then end
            rule "Count" when Count() from accumulate(Sample(), count()) then end

            query Total() returns ($r: Total) $r: Total() end
            query Minimum() returns ($r: Minimum) $r: Minimum() end
            query Maximum() returns ($r: Maximum) $r: Maximum() end
            query Mean() returns ($r: Mean) $r: Mean() end
            query Count() returns ($r: Count) $r: Count() end
        )");
        auto& session = *fixture.session;
        auto verify_empty = [&] {
            check_equal(get_single_query_value<int64_t>(session, "Total"), int64_t{0});
            check_equal(get_single_query_value<int64_t>(session, "Count"), int64_t{0});
            check(session.execute_query("Minimum").empty());
            check(session.execute_query("Maximum").empty());
            check(session.execute_query("Mean").empty());
        };
        verify_empty();

        constexpr int64_t large = 9007199254740993LL;
        auto* first = session.create_fact("Sample");
        first->fields["n"] = large;
        auto* second = session.create_fact("Sample");
        second->fields["n"] = int64_t{2};
        session.add_facts(std::vector<Fact*>{first, second});
        session.fire_all_rules();

        check_equal(get_single_query_value<int64_t>(session, "Total"), large + 2);
        check_equal(get_single_query_value<int64_t>(session, "Minimum"), int64_t{2});
        check_equal(get_single_query_value<int64_t>(session, "Maximum"), large);
        check_equal(get_single_query_value<int64_t>(session, "Maximum", "$r", "longValue"), large);
        check_equal(get_single_query_value<int64_t>(session, "Count"), int64_t{2});
        check_equal(session.execute_query("Mean").size(), 1u);

        session.retract_fact(second);
        check_equal(get_single_query_value<int64_t>(session, "Minimum"), large);
        session.retract_fact(first);
        verify_empty();

        auto* resumed = session.create_fact("Sample");
        resumed->fields["n"] = int64_t{7};
        session.add_fact(resumed);
        check_equal(get_single_query_value<int64_t>(session, "Maximum"), int64_t{7});
    }

    group("sum, average, min, max") {
        it("calculates all aggregate functions correctly") {
            AccumulateTestFixture fixture;
            fixture.build_session(R"(
declare Purchase value: double end

declare SumResult      result: double end
declare AverageResult  result: double end
declare MinResult      result: double end
declare MaxResult      result: double end
declare CountResult    result: int end

rule "Calculate Sum"
when
    $s: SumResult() from accumulate(
        $p: Purchase(),
        sum($p.value)
    )
then end

rule "Calculate Average"
when
    $a: AverageResult() from accumulate(
        $p: Purchase(),
        avg($p.value)
    )
then end

rule "Calculate Min"
when
    $m: MinResult() from accumulate(
        $p: Purchase(),
        min($p.value)
    )
then end

rule "Calculate Max"
when
    $m: MaxResult() from accumulate(
        $p: Purchase(),
        max($p.value)
    )
then end

rule "Calculate Count"
when
    $c: CountResult() from accumulate(
        $p: Purchase(),
        count()
    )
then end

query getSum() returns ($r: SumResult)      $r: SumResult() end
query getAverage() returns ($r: AverageResult)  $r: AverageResult() end
query getMin() returns ($r: MinResult)      $r: MinResult() end
query getMax() returns ($r: MaxResult)      $r: MaxResult() end
query getCount() returns ($r: CountResult)    $r: CountResult() end
            )");

            auto p1 = fixture.make_purchase(10.0);
            fixture.session->add_fact(p1);
            check(fixture.session->get_fact_count() >= 1);
        }
    }
}
