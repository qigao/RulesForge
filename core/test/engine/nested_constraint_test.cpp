#include "runtime/stateful_session.hpp"
#include "test_helpers.hpp"
#include <tinytest.hpp>

namespace {
std::shared_ptr<ValueMap> metrics(bool ready, int64_t tick, double load) {
  auto result = std::make_shared<ValueMap>();
  result->entries["ready"] = ready;
  result->entries["tick"] = tick;
  result->entries["load"] = load;
  return result;
}
std::unique_ptr<StatefulSession> nested_session(std::string const &constraint) {
  ParsingResult parsed;
  auto kb = build_knowledge_base("declare Metrics ready: bool tick: long load: double end\n"
                                 "declare Snapshot metrics: Metrics end\n"
                                 "declare Request tick: long metrics: Metrics end\n"
                                 "query Matches() returns ($request: Request, $row: Snapshot) $request: Request() $row: Snapshot(" +
                                     constraint +
                                     ") end\n"
                                     "query Missing() returns ($request: Request) $request: Request() not Snapshot(" +
                                     constraint + ") end\n",
                                 parsed);
  if (!parsed.success)
    throw_parse_failure(parsed);
  auto session = kb->create_session();
  auto request = std::make_shared<Fact>();
  request->type = "Request";
  request->fields["tick"] = int64_t(123);
  request->fields["metrics"] = metrics(true, 123, 40);
  session->add_fact(request);
  return session;
}
std::shared_ptr<Fact> snapshot(StatefulSession &session, bool ready = true) {
  auto fact = std::make_shared<Fact>();
  fact->type = "Snapshot";
  fact->fields["metrics"] = metrics(ready, 123, 60);
  session.add_fact(fact);
  return fact;
}
} // namespace

suite("Declared nested scalar constraint admission") {
  it("uses explicit candidate and outer field slots in direct, indexed and temporal comparisons") {
    ParsingResult parsed;
    auto kb = build_knowledge_base(R"(
        declare Metrics ready: bool tick: long load: double end
        declare Request metrics: Metrics end
        declare Snapshot metrics: Metrics expected: long deadline: long end
        query Direct() returns ($row: Snapshot)
            Request($m: metrics)
            $row: Snapshot(metrics.tick == $m.tick && expected == $row.metrics.tick)
        end
        query Temporal() returns ($row: Snapshot)
            Request($m: metrics)
            $row: Snapshot(metrics.tick after $m.tick && metrics.tick before $row.deadline)
        end
        query Missing() returns ($request: Request)
            $request: Request($m: metrics)
            not ($row: Snapshot(metrics.tick == $m.tick && expected == $row.metrics.tick))
        end
    )", parsed);
    if (!parsed.success) throw_parse_failure(parsed);
    auto session = kb->create_session();
    auto* request = session->create_fact("Request");
    request->fields["metrics"] = metrics(true, 123, 40);
    session->add_fact(request);
    auto row = std::make_shared<Fact>();
    row->type = "Snapshot";
    row->fields["metrics"] = metrics(true, 123, 60);
    row->fields["expected"] = int64_t{123};
    row->fields["deadline"] = int64_t{125};
    session->add_fact(row);
    check_equal(session->execute_query("Direct").size(), 1u);
    check_equal(session->execute_query("Temporal").size(), 0u);
    check_equal(session->execute_query("Missing").size(), 0u);
    session->update_fact(row.get(), [](Fact& value) {
        value.fields["metrics"] = metrics(true, 124, 60);
    });
    check_equal(session->execute_query("Direct").size(), 0u);
    check_equal(session->execute_query("Temporal").size(), 1u);
    check_equal(session->execute_query("Missing").size(), 1u);
    session->retract_fact(row);
    check_equal(session->execute_query("Temporal").size(), 0u);

    // A new right fact with the old key must not see stale left buckets
    // after the enclosing owner changes its indexed leaf.
    auto next = std::make_shared<Fact>();
    next->type = "Snapshot";
    next->fields["metrics"] = metrics(true, 123, 60);
    next->fields["expected"] = int64_t{123};
    next->fields["deadline"] = int64_t{125};
    session->add_fact(next);
    check_equal(session->execute_query("Direct").size(), 1u);
    session->update_fact(request, [](Fact& value) {
        value.fields["metrics"] = metrics(true, 124, 40);
    });
    check_equal(session->execute_query("Direct").size(), 0u);
    session->update_fact(next.get(), [](Fact& value) {
        value.fields["metrics"] = metrics(true, 124, 60);
        value.fields["expected"] = int64_t{124};
    });
    check_equal(session->execute_query("Direct").size(), 1u);

    // Removal of a key must retract the admitted match, and restoring it
    // must produce exactly one match, not a duplicate stale bucket entry.
    session->update_fact(next.get(), [](Fact& value) {
        // InternedKeyMap exposes clear and insertion, not per-key erase.
        // Preserve every other field while removing the indexed record.
        value.fields.clear();
        value.fields["expected"] = int64_t{124};
        value.fields["deadline"] = int64_t{125};
    });
    check_equal(session->execute_query("Direct").size(), 0u);
    session->update_fact(next.get(), [](Fact& value) {
        value.fields["metrics"] = metrics(true, 124, 60);
    });
    check_equal(session->execute_query("Direct").size(), 1u);
    session->retract_fact(next);
    check_equal(session->execute_query("Direct").size(), 0u);
  }

  it("reads a nested collection alias through its pre-lowered unnest source path") {
    ParsingResult parsed;
    auto kb = build_knowledge_base(R"(
        declare Item value: long end
        declare Batch rows: List<Item> end
        declare Container batch: Batch threshold: long end
        query Elements() returns ($v: int)
            $c: Container($b: batch && $min: threshold)
            $i: Item($v: value && value > $min+1) from unnest($b.rows)
        end
    )", parsed);
    if (!parsed.success) throw_parse_failure(parsed);
    auto session = kb->create_session();
    auto* low = session->create_fact("Item");
    low->fields["value"] = int64_t{11};
    session->add_fact(low);
    auto* high = session->create_fact("Item");
    high->fields["value"] = int64_t{20};
    session->add_fact(high);
    auto batch = std::make_shared<ValueMap>();
    batch->entries["rows"] = FactList{{low, high}};
    auto owner = std::make_shared<Fact>();
    owner->type = "Container";
    owner->fields["batch"] = batch;
    owner->fields["threshold"] = int64_t{10};
    session->add_fact(owner);
    auto result = session->execute_query("Elements");
    check_equal(result.size(), 1u);
    if (result.size() == 1u) {
      auto const value = result.single().getValue("$v");
      check(value.has_value());
      if (value) check_equal(std::get<int64_t>(*value), int64_t{20});
    }
    session->retract_fact(owner);
    check_equal(session->execute_query("Elements").size(), 0u);
  }

  it("lowers nested aliases and candidate-local fields across correlated, exists and not predicates") {
    ParsingResult parsed;
    auto kb = build_knowledge_base(R"(
        declare Metrics ready: bool tick: long load: double end
        declare Request metrics: Metrics end
        declare Snapshot metrics: Metrics offset: long end
        query Joined() returns ($r: Request, $s: Snapshot)
            $r: Request($m: metrics)
            $s: Snapshot(metrics.tick == $m.tick + $offset)
            eval($m.tick + $s.metrics.tick == 247)
        end
        query Witness() returns ($request: Request)
            $request: Request($m: metrics)
            exists ($s: Snapshot(metrics.tick == $m.tick + $s.offset))
        end
        query Missing() returns ($request: Request)
            $request: Request($m: metrics)
            not ($s: Snapshot(metrics.tick == $m.tick + $s.offset))
        end
    )", parsed);
    if (!parsed.success) throw_parse_failure(parsed);
    auto session = kb->create_session();
    auto* request = session->create_fact("Request");
    request->fields["metrics"] = metrics(true, 123, 40);
    session->add_fact(request);
    auto row = std::make_shared<Fact>();
    row->type = "Snapshot";
    row->fields["metrics"] = metrics(true, 124, 60);
    row->fields["offset"] = int64_t{1};
    session->add_fact(row);
    check_equal(session->execute_query("Joined").size(), 1u);
    check_equal(session->execute_query("Witness").size(), 1u);
    check_equal(session->execute_query("Missing").size(), 0u);
    session->update_fact(row.get(), [](Fact& fact) { fact.fields["offset"] = int64_t{2}; });
    check_equal(session->execute_query("Joined").size(), 0u);
    check_equal(session->execute_query("Witness").size(), 0u);
    check_equal(session->execute_query("Missing").size(), 1u);
  }

  it("lowers nested aggregate source aliases separately from enclosing match slots") {
    ParsingResult parsed;
    auto kb = build_knowledge_base(R"(
        declare Metrics ready: bool tick: long load: double end
        declare Request metrics: Metrics end
        declare Snapshot metrics: Metrics end
        declare Output end
        rule "AliasSum" when
            $r: Request($m: metrics)
            Number(result >= 246) from accumulate(
                Snapshot($n: metrics),
                sum($m.tick + $n.tick)
            )
        then insertLogical Output {} end
        query Outputs() returns ($o: Output) $o: Output() end
    )", parsed);
    if (!parsed.success) throw_parse_failure(parsed);
    auto session = kb->create_session();
    auto* request = session->create_fact("Request");
    request->fields["metrics"] = metrics(true, 123, 40);
    session->add_fact(request);
    auto row = snapshot(*session);
    session->fire_all_rules();
    check_equal(session->execute_query("Outputs").size(), 1u);
    session->update_fact(row.get(), [](Fact& fact) {
      fact.fields["metrics"] = metrics(true, 122, 60);
    });
    session->fire_all_rules();
    check_equal(session->execute_query("Outputs").size(), 0u);
  }

  it("executes typed nested and indexed paths through LHS and RHS") {
    ParsingResult parsed;
    auto kb = build_knowledge_base(R"(
        declare Metrics ready: bool tick: long load: double end
        declare Snapshot metrics: Metrics readings: List<long> attrs: Map<String,long> end
        declare Output value: long end
        rule "TypedPaths" when
            $row: Snapshot(metrics.ready == true && readings[-1] > 10 && attrs["key"] > 0)
            eval($row.metrics.tick == 123)
        then
            insert Output {value = $row.readings[0] + $row.attrs["key"]}
        end
        query Outputs() returns ($o: Output) $o: Output() end
    )", parsed);
    if (!parsed.success) throw_parse_failure(parsed);
    auto session = kb->create_session();
    auto* row = session->create_fact("Snapshot");
    row->fields["metrics"] = metrics(true, 123, 60);
    row->fields["readings"] = make_typed_list({int64_t{11}, int64_t{20}});
    auto attrs = std::make_shared<ValueMap>();
    attrs->entries["key"] = int64_t{5};
    row->fields["attrs"] = attrs;
    session->add_fact(row);
    check_equal(session->fire_all_rules(), 1);
    auto outputs = session->execute_query("Outputs");
    check_equal(outputs.size(), size_t{1});
    if (outputs.size() == 1u) {
        auto const value = outputs.single().getFieldAs<int64_t>("$o", "value");
        check(value.has_value());
        if (value) check_equal(*value, int64_t{16});
    }
  }

  it("reads owned DataBind record fields through a dotted path") {
    Fact fact;
    fact.fields["metrics"] = metrics(true, 123, 60);
    auto ready = fact.get_field("metrics.ready");
    check_true(ready.has_value());
    check_true(std::get<bool>(*ready));
    auto time = fact.get_field("metrics.tick");
    check_true(time.has_value());
    check_equal(std::get<int64_t>(*time), 123);
    check_false(fact.get_field("metrics.absent").has_value());
  }
  it("reads nested map children and preserves explicit null-safe access") {
    Fact fact;
    auto outer = std::make_shared<ValueMap>();
    outer->entries["child"] = metrics(true, 123, 60);
    fact.fields["metrics"] = outer;
    auto nested = fact.get_field("metrics.child.ready");
    check_true(nested.has_value());
    check_true(std::get<bool>(*nested));
    auto indexed = fact.get_field("metrics[\"child\"].tick");
    check_true(indexed.has_value());
    check_equal(std::get<int64_t>(*indexed), 123);
    fact.fields["metrics"] = std::shared_ptr<ValueMap>{};
    check_false(fact.get_field("metrics.ready").has_value());
    auto safe = fact.get_field("metrics?.ready");
    check_true(safe.has_value());
    check_true(std::holds_alternative<NilValue>(*safe));
    fact.fields.clear();
    check_false(fact.get_field("metrics.ready").has_value());
    safe = fact.get_field("metrics?.ready");
    check_true(safe.has_value());
    check_true(std::holds_alternative<NilValue>(*safe));
  }
  it("matches nil through optional access when the receiver field is absent") {
    auto session = nested_session("metrics?.ready == nil");
    auto* row = session->create_fact("Snapshot");
    session->add_fact(row);
    check_equal(session->execute_query("Matches").size(), 1u);
    check_equal(session->execute_query("Missing").size(), 0u);
  }
  it("resolves nested scalar types and values on both sides of a join") {
    auto session = nested_session("metrics.load > $request.metrics.load");
    snapshot(*session);
    check_equal(session->execute_query("Matches").size(), 1u);
  }
  it("preserves false boolean values instead of treating record existence as truth") {
    auto session = nested_session("metrics.ready == false");
    snapshot(*session, false);
    check_equal(session->execute_query("Matches").size(), 1u);
    check_equal(session->execute_query("Missing").size(), 0u);
  }
  it("uses the boolean leaf type for a nested literal predicate and its NOT blocker") {
    auto session = nested_session("metrics.ready == true");
    snapshot(*session);
    check_equal(session->execute_query("Matches").size(), 1u);
    check_equal(session->execute_query("Missing").size(), 0u);
  }
  it("uses the numeric leaf type for a nested threshold") {
    auto session = nested_session("metrics.load >= 40.0");
    snapshot(*session);
    check_equal(session->execute_query("Matches").size(), 1u);
  }
  it("joins a nested timestamp to a bound scalar without comparing the containing object") {
    auto session = nested_session("metrics.tick == $request.tick && metrics.ready == true");
    snapshot(*session);
    check_equal(session->execute_query("Matches").size(), 1u);
  }
  it("retracts and recreates nested matches after UPDATE replaces the record") {
    auto session = nested_session("metrics.ready == true && metrics.load >= 40.0");
    auto fact = snapshot(*session);
    check_equal(session->execute_query("Matches").size(), 1u);
    session->update_fact(fact.get(),
                         [](Fact &value) { value.fields["metrics"] = metrics(false, 123, 60); });
    check_equal(session->execute_query("Matches").size(), 0u);
    check_equal(session->execute_query("Missing").size(), 1u);
    session->update_fact(fact.get(),
                         [](Fact &value) { value.fields["metrics"] = metrics(true, 123, 60); });
    check_equal(session->execute_query("Matches").size(), 1u);
  }
}
