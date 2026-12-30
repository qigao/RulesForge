#include "runtime/continuous_session.hpp"
#include "rfl_parser.hpp"
#include "test_helpers.hpp"
#include "tinytest.hpp"

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace rulesforge;

namespace {

std::shared_ptr<KnowledgeBase> build_continuous_kb() {
  ParsingResult result;
  auto kb = build_knowledge_base(R"(
    declare Event
      value: int
    end
    declare Alert
      value: int
    end

    rule "Emit Alert"
    when
      $e : Event() from entry-point "events"
    then
      insert Alert { value = 7 }
    end

    query Alerts() returns ($a: Alert)
      $a : Alert()
    end
  )", result);
  if (!result.success) throw_parse_failure(result);
  return kb;
}

std::shared_ptr<KnowledgeBase> build_window_kb() {
  ParsingResult result;
  auto kb = build_knowledge_base(R"(
    declare Event
      value: int
    end
    declare CountResult
      result: double
    end
    declare WindowCount
      count: double
    end

    rule "Count Window"
    when
      $c : CountResult(result > 0) from accumulate(
        Event() over window:time(100ms) from entry-point "events",
        count()
      )
    then
      insertLogical WindowCount { count = $c.result }
    end

    query Counts() returns ($c: WindowCount)
      $c : WindowCount()
    end
  )", result);
  if (!result.success) throw_parse_failure(result);
  return kb;
}

std::string grouped_rule(std::string const& window, std::string const& grouping) {
  return R"(
    declare Event value: int, device: String, point: String end
    declare Total result: double, device: String, point: String end
    declare Alert body: String, tag: String end
    rule "Grouped" when
      $t: Total(result >= 2) from accumulate(
        Event(value > 0) )" + window + R"( from entry-point "events",
        count() )" + grouping + R"()
    then
      insert Alert { body = $t.device, tag = $t.point }
    end
  )";
}

std::shared_ptr<KnowledgeBase> grouped_kb(std::string const& window, int limit) {
  ParsingResult result;
  auto kb = build_knowledge_base(grouped_rule("over window:" + window,
      "group_by(" + std::to_string(limit) + ", device, point)"), result);
  if (!result.success) throw_parse_failure(result);
  return kb;
}

std::shared_ptr<KnowledgeBase> build_two_rule_kb() {
  ParsingResult result;
  auto kb = build_knowledge_base(R"(
    declare Event value: int end
    declare First value: int end
    declare Second value: int end

    rule "First Rule"
    when
      Event() from entry-point "events"
    then
      insert First { value = 1 }
    end

    rule "Second Rule"
    when
      Event() from entry-point "events"
    then
      insert Second { value = 2 }
    end
  )", result);
  if (!result.success) throw_parse_failure(result);
  return kb;
}

std::shared_ptr<KnowledgeBase> build_recovery_kb() {
  ParsingResult result;
  auto kb = build_knowledge_base(R"(
    declare Event value: int end
    declare Alert value: int end

    rule "Emit Primary Alert"
    when
      Event() from entry-point "events"
    then
      insert Alert { value = 1 }
    end

    rule "Emit Additional Alert"
    when
      Event(value == 2) from entry-point "events"
    then
      insert Alert { value = 2 }
    end

    query Events() returns ($e: Event)
      $e : Event() from entry-point "events"
    end
    query Alerts() returns ($a: Alert)
      $a : Alert()
    end
  )", result);
  if (!result.success) throw_parse_failure(result);
  return kb;
}

EventEnvelope event(std::string id, std::int64_t event_time, std::int64_t value) {
  auto fact = std::make_shared<Fact>();
  fact->type = "Event";
  fact->fields["value"] = value;
  return {std::move(id), "events", event_time, std::move(fact)};
}

EventEnvelope reading(int time, std::string device, std::string point, int value = 1) {
  auto input = event(std::to_string(time), time, value);
  input.fact->fields["device"] = std::move(device);
  input.fact->fields["point"] = std::move(point);
  return input;
}

std::string alert_field(ContinuousStepResult const& step, char const* name) {
  auto const& fields = step.outputs.at(0).fields;
  auto const field = fields.find(name);
  if (field == fields.end()) throw std::runtime_error("Missing alert field");
  return std::get<std::string>(field->second);
}

ContinuousSessionConfig config(std::vector<std::string> output_types = {}) {
  ContinuousSessionConfig value;
  value.max_active_events = 16;
  value.max_dedup_entries = 32;
  value.max_pending_result_batches = 16;
  value.max_pending_results = 64;
  value.max_input_batch_size = 8;
  value.max_replay_steps = 64;
  value.max_rules_per_step = 64;
  value.allowed_lateness_ms = 10;
  value.event_retention_ms = 100;
  value.dedup_retention_ms = 200;
  value.max_event_time_lead_ms = 1000;
  value.output_fact_types = std::move(output_types);
  return value;
}

} // namespace

suite("Continuous Session") {
  group("entry points") {
    it("rejects an unknown route before mutating working memory") {
      auto kb = build_continuous_kb();
      auto session = kb->create_session();
      auto fact = std::make_shared<Fact>();
      fact->type = "Event";
      fact->fields["value"] = int64_t(1);

      check_throws_as(session->insert_into("missing", fact), std::invalid_argument);
      check_equal(session->get_fact_count(), 0);
      check_equal(static_cast<int>(fact->id), 0);
    }
  }

  group("event processing") {
    it("replays the original native string after the caller reuses its buffer") {
      ParsingResult parsed;
      auto kb = build_knowledge_base(R"(
        declare Event label: String end
        declare Alert value: int end
        rule "first" when Event(label == "one") from entry-point "events"
        then insert Alert { value = 1 } end
        rule "overflow" when Event(label == "two") from entry-point "events"
        then insert Alert { value = 2 } insert Alert { value = 3 } end
        query Alerts() returns ($a: Alert) $a : Alert() end
      )", parsed);
      check_true(parsed.success);
      check_not_null(kb.get());
      auto const* td = kb->type_catalog().find_by_name("Event");
      check_not_null(td);
      auto limits = config({"Alert"});
      limits.max_pending_results = 1;
      ContinuousSession session(kb, limits);
      char text[] = "one";
      NativeStringSlot input{text, 3};
      auto first = session.push_cmeta(td->type_id, &input, sizeof(input), "one", "events", 1);
      session.acknowledge(first.batch_id);
      text[0] = 't';
      text[1] = 'w';
      text[2] = 'o';
      check_throws_as(session.push_cmeta(td->type_id, &input, sizeof(input), "two", "events", 2),
                      std::length_error);
      check_equal(session.metrics().replay_recoveries, 1u);
      check_equal(session.execute_query("Alerts").size(), 1u);
    }

    it("pushes one event and captures immutable output") {
      ContinuousSession session(build_continuous_kb(), config({"Alert"}));
      auto result = session.push(event("event-1", 100, 7));

      check(result.status == ContinuousStepStatus::Committed);
      check_equal(result.rules_fired, 1);
      check_equal(result.outputs.size(), 1);
      check_equal(result.outputs[0].fact_type, "Alert");
      auto field = result.outputs[0].fields.find("value");
      check(field != result.outputs[0].fields.end());
      check_equal(static_cast<int>(std::get<int64_t>(field->second)), 7);

      session.acknowledge(result.batch_id);
      check_equal(session.metrics().pending_result_batches, 0);
    }

    it("rejects duplicate and late events without changing active state") {
      ContinuousSession session(build_continuous_kb(), config());
      auto first = session.push(event("event-1", 100, 1));
      session.acknowledge(first.batch_id);
      auto watermark = session.advance_watermark(150);
      session.acknowledge(watermark.batch_id);

      check_throws_as(session.push(event("event-1", 151, 2)), std::invalid_argument);
      check_throws_as(session.push(event("event-2", 139, 2)), std::invalid_argument);
      check_equal(session.metrics().active_events, 1);
      check_equal(session.metrics().dedup_entries, 1);
    }

    it("validates a batch before inserting any event") {
      ContinuousSession session(build_continuous_kb(), config());
      std::vector<EventEnvelope> events;
      events.push_back(event("same", 100, 1));
      events.push_back(event("same", 101, 2));

      check_throws_as(session.push_batch(events), std::invalid_argument);
      check_equal(session.metrics().active_events, 0);
      check_equal(session.metrics().dedup_entries, 0);
    }

    it("restores the last committed state after a failed step") {
      auto recovery_config = config({"Alert"});
      recovery_config.max_pending_results = 1;
      ContinuousSession session(build_recovery_kb(), std::move(recovery_config));
      auto first = session.push(event("one", 1, 1));
      session.acknowledge(first.batch_id);

      check_throws_as(session.push(event("two", 2, 2)), std::length_error);
      check(session.is_consistent());
      check_equal(session.execute_query("Events").size(), 1);
      check_equal(session.execute_query("Alerts").size(), 1);
      check_equal(session.metrics().active_events, 1);
      check_equal(session.metrics().dedup_entries, 1);
      check_equal(session.metrics().accepted_events, 1);
      check_equal(session.metrics().replay_recoveries, 1);

      auto resumed = session.push(event("three", 3, 3));
      check_equal(static_cast<int>(resumed.batch_id), 2);
      session.acknowledge(resumed.batch_id);
      check_equal(session.execute_query("Events").size(), 2);
      check_equal(session.execute_query("Alerts").size(), 2);
    }
  }

  group("grouped windows") {
    it("rejects malformed, unbounded or ill-typed groups") {
      for (auto clause : {"group_by()", "group_by(0, device)", "group_by(4294967296, device)",
                          "group_by(1)", "group_by(1,)", "group_by(1, device, device)",
                          "group_by(1, value)", "group_by(1, unknown)", "group_by(1, device.x)"}) {
        ParsingResult result;
        check(!try_parse_drl(grouped_rule("over window:length(2)", clause), result));
      }
      ParsingResult result;
      check(!try_parse_drl(grouped_rule("", "group_by(1, device)"), result));
      auto valid = grouped_rule("over window:length(3)", "group_by(1, device)");
      for (auto type : {"Event", "Total"}) {
        auto invalid = valid;
        auto const field = invalid.find("device: String", invalid.find(std::string("declare ") + type));
        invalid.replace(field, 14, "device: int");
        check(!try_parse_drl(invalid, result));
      }
      valid.insert(valid.find("$t:"), "Event() from entry-point \"events\" ");
      check(!try_parse_drl(valid, result));
    }

    it("keeps tuple boundaries and restores committed groups after overflow") {
      ContinuousSession session(grouped_kb("length(2)", 2), config({"Alert"}));
      for (auto const& input : {reading(1,"a|b","c"), reading(2,"a","b|c"), reading(3,"x","y",0)}) {
        auto step = session.push(input);
        check(step.outputs.empty());
        session.acknowledge(step.batch_id);
      }
      check_throws_as(session.push(reading(4,"a","c")), std::length_error);
      for (int i : {5,6}) {
        auto step = session.push(reading(i,"a|b","c"));
        check_equal(step.outputs.size(), 1u);
        check_equal(alert_field(step, "body"), std::string("a|b"));
        check_equal(alert_field(step, "tag"), std::string("c"));
        session.acknowledge(step.batch_id);
      }
    }

    it("rolls back partial time-window visibility when too many groups become ready") {
      ContinuousSession session(grouped_kb("time(10ms)", 1), config({"Alert"}));
      for (auto const& input : {reading(1,"a","p"), reading(2,"a","p"), reading(3,"b","p")}) {
        auto step = session.push(input);
        session.acknowledge(step.batch_id);
      }
      check_throws_as(session.advance_watermark(3), std::length_error);
      auto step = session.advance_watermark(2);
      check_equal(step.outputs.size(), 1u);
      check_equal(alert_field(step, "body"), std::string("a"));
      session.acknowledge(step.batch_id);
    }

    it("expires an empty tuple before admitting another on the same watermark") {
      ContinuousSession session(grouped_kb("time(10ms)", 1), config({"Alert"}));
      for (auto const& input : {reading(1,"a","p"), reading(11,"b","p"), reading(12,"b","p")}) {
        auto step = session.push(input);
        check(step.outputs.empty());
        session.acknowledge(step.batch_id);
      }
      for (int time : {1,12,22}) {
        auto step = session.advance_watermark(time);
        check_equal(step.outputs.size(), time == 12 ? 1u : 0u);
        if (time == 12) check_equal(alert_field(step, "body"), std::string("b"));
        session.acknowledge(step.batch_id);
      }
    }
  }

  group("event time") {
    it("admits out-of-order time-window facts only when their timestamps become visible") {
      auto settings = config({"WindowCount"});
      settings.event_retention_ms = 350;
      settings.dedup_retention_ms = 500;
      ContinuousSession session(build_window_kb(), std::move(settings));
      auto count_in = [](ContinuousStepResult const& step) {
        auto const& fields = step.outputs.front().fields;
        auto count = fields.find("count");
        if (count == fields.end()) throw std::runtime_error("Missing window count");
        return std::get<double>(count->second);
      };
      auto later = session.push(event("later", 200, 2));
      check(later.outputs.empty());
      session.acknowledge(later.batch_id);
      auto earlier = session.push(event("earlier", 100, 1));
      check(earlier.outputs.empty());
      session.acknowledge(earlier.batch_id);

      auto first = session.advance_watermark(100);
      check_equal(first.outputs.size(), 1u);
      check_equal(count_in(first), 1.0);
      session.acknowledge(first.batch_id);

      auto next = session.advance_watermark(200);
      check_equal(next.events_expired, 1u);
      check_equal(next.outputs.size(), 1u);
      check_equal(count_in(next), 1.0);
      session.acknowledge(next.batch_id);

      auto last = session.advance_watermark(300);
      check_equal(last.events_expired, 1u);
      check(last.outputs.empty());
      check(session.execute_query("Counts").empty());
      session.acknowledge(last.batch_id);
    }

    it("rejects a decreasing watermark") {
      ContinuousSession session(build_continuous_kb(), config());
      auto first = session.advance_watermark(100);
      session.acknowledge(first.batch_id);
      check_throws_as(session.advance_watermark(99), std::invalid_argument);
    }
  }

  group("resource bounds") {
    it("returns drain required when the per-step rule budget is exhausted") {
      auto limits = config({"First", "Second"});
      limits.max_rules_per_step = 1;
      ContinuousSession session(build_two_rule_kb(), limits);

      auto first = session.push(event("one", 1, 1));
      check(first.status == ContinuousStepStatus::DrainRequired);
      check_equal(first.rules_fired, 1);
      session.acknowledge(first.batch_id);

      auto second = session.drain();
      check(second.status == ContinuousStepStatus::Committed);
      check_equal(second.rules_fired, 1);
      session.acknowledge(second.batch_id);
    }

    it("requires result batches to be acknowledged in order") {
      ContinuousSession session(build_continuous_kb(), config());
      auto first = session.push(event("one", 1, 1));
      auto second = session.push(event("two", 2, 2));
      check_throws_as(session.acknowledge(second.batch_id), std::invalid_argument);
      session.acknowledge(first.batch_id);
      session.acknowledge(second.batch_id);
    }

    it("rejects active event growth beyond the configured limit") {
      auto limits = config();
      limits.max_active_events = 1;
      ContinuousSession session(build_continuous_kb(), limits);
      auto first = session.push(event("one", 1, 1));
      session.acknowledge(first.batch_id);
      check_throws_as(session.push(event("two", 2, 2)), std::length_error);
      check_equal(session.metrics().active_events, 1);
    }

    it("releases active capacity before deduplication retention expires") {
      auto limits = config();
      limits.max_active_events = 1;
      limits.event_retention_ms = 10;
      limits.dedup_retention_ms = 100;
      ContinuousSession session(build_continuous_kb(), limits);
      auto first = session.push(event("one", 1, 1));
      session.acknowledge(first.batch_id);
      auto expired = session.advance_watermark(20);
      session.acknowledge(expired.batch_id);

      check_equal(session.metrics().active_events, 0);
      check_equal(session.metrics().dedup_entries, 1);
      check_throws_as(session.push(event("one", 20, 2)), std::invalid_argument);
      auto second = session.push(event("two", 20, 2));
      session.acknowledge(second.batch_id);
      check_equal(session.metrics().active_events, 1);
    }
  }
}
