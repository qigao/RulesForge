#include "model/value_types.hpp"
#include "rules_forge.h"
#include <array>
#include <barrier>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>
#include <thread>
#include <tinytest.hpp>
#include <vector>

namespace {
std::filesystem::path directory = RF_PROGRAM_TEST_DIR;
std::string read(char const *name) {
  std::ifstream f(directory / name, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}
void write(char const *name, std::string const &source) {
  std::ofstream f(directory / name, std::ios::binary);
  f << source;
  if (!f)
    throw std::runtime_error("fixture write failed");
}
void ok(ruleforge_status_t s) {
  if (s != RULES_FORGE_OK)
    throw std::runtime_error(ruleforge_get_last_error_message());
}
double read_double_field(ruleforge_fact_t fact, char const *field) {
  cmeta_data_desc const *desc = nullptr;
  void const *data = nullptr;
  size_t size = 0;
  ok(ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size));
  if (!desc || !data || desc->kind != CMETA_DATA_FLOAT)
    throw std::runtime_error("expected double field");
  double val = 0;
  std::memcpy(&val, data, sizeof(double));
  return val;
}

struct Fixture {
  ruleforge_program_t program = nullptr;
  std::vector<ruleforge_stateful_session_t> sessions;
  std::vector<ruleforge_continuous_session_t> continuous_sessions;
  std::string pricing = read("pricing.toad"), tax = read("tax.toad"), rules = read("pricing.rfl"),
              bundle = read("bundle.json"), schema = read("order.schema");
  ~Fixture() {
    for (auto s : continuous_sessions)
      ok(ruleforge_continuous_session_destroy(s));
    for (auto s : sessions)
      if (s)
        ok(ruleforge_session_destroy(s));
    if (program) {
      ok(ruleforge_program_close(program));
      ok(ruleforge_program_destroy(program));
    }
    write("pricing.toad", pricing);
    write("tax.toad", tax);
    write("pricing.rfl", rules);
    write("bundle.json", bundle);
    write("order.schema", schema);
  }
  void create() {
    ok(ruleforge_program_create((directory / "bundle.json").string().c_str(), &program));
  }
  ruleforge_stateful_session_t session() {
    ruleforge_stateful_session_t s = nullptr;
    ok(ruleforge_program_create_session(program, &s));
    sessions.push_back(s);
    return s;
  }
  ruleforge_continuous_session_t continuous_session() {
    static char const *const outputs[] = {"WindowPrice"};
    ruleforge_continuous_config_t config;
    ok(ruleforge_continuous_config_init(&config));
    config.max_pending_result_batches = 1;
    config.output_fact_types = outputs;
    config.output_fact_type_count = 1;
    ruleforge_continuous_session_t s = nullptr;
    ok(ruleforge_program_create_continuous_session(program, &config, &s));
    continuous_sessions.push_back(s);
    return s;
  }
  void create_window_program() {
    write("pricing.rfl", R"(
import schema "order.schema"
declare WindowAmount
    result: double
end
declare WindowPrice
    total: double
end
rule "Price from window"
when
    $amount: WindowAmount(result > 0) from accumulate(
        $order: Order() over window:time(100ms) from entry-point "orders",
        sum($order.amount)
    )
then
    call "pricing.calculate"($amount.result) into $price
    insert WindowPrice { total = $price.total }
end
)");
    create();
  }
  std::string prepare_ema(std::string const &state = R"({"key_parameters":[0,1],"max_keys":3})") {
    write("order.schema", schema + "\nmessage Reading { string device; string point; double value; }\n");
    write("pricing.rfl", R"(
import schema "order.schema"
declare WindowPrice total: double end
rule "Sample"
when
    $r: Reading() from entry-point "readings"
then
    call "pricing.calculate"($r.device, $r.point, $r.value) into $price
    insert WindowPrice { total = $price.total }
end
)");
    write("pricing.toad", R"(
function calculate(device, point, x, prior) {
    if (prior == null) { return map {total: x}; };
    return map {total: (prior.total + x) / 2.0};
};
export("calculate");
)");
    auto text = bundle;
    std::string const args = R"("parameters":["double"])";
    text.replace(text.find(args), args.size(),
                 R"("parameters":["string","string","double"],"state":)" + state);
    write("bundle.json", text);
    return text;
  }
  void reload() {
    ok(ruleforge_program_reload(program, (directory / "bundle.json").string().c_str()));
  }
  ruleforge_fact_t add_order(ruleforge_stateful_session_t s) {
    static char const kOrder[] = "{\"amount\":15,\"total\":0,\"done\":false}";
    ruleforge_fact_t *facts = nullptr;
    int loaded = 0;
    ok(ruleforge_session_insert_encoded(s, "Order", RULES_FORGE_FORMAT_JSON, kOrder, sizeof(kOrder) - 1,
                                        nullptr, 0, &facts, &loaded));
    ruleforge_fact_t fact = (facts && loaded > 0) ? facts[0] : nullptr;
    ruleforge_fact_array_free(facts);
    return fact;
  }
  double run(ruleforge_stateful_session_t s) {
    ruleforge_fact_t fact = add_order(s);
    int fired = 0;
    ok(ruleforge_session_fire_all_rules(s, 10, &fired));
    if (fired != 1)
      throw std::runtime_error("unexpected fired count");
    return read_double_field(fact, "total");
  }
};

using ContinuousResult = std::unique_ptr<ruleforge_continuous_result_handle_s,
                                         decltype(&ruleforge_continuous_result_destroy)>;

ContinuousResult push_order(ruleforge_continuous_session_t session, char const *id,
                            int64_t event_time) {
  static char const kOrder[] = R"({"amount":15,"total":0,"done":false})";
  ruleforge_continuous_result_t result = nullptr;
  ok(ruleforge_continuous_push_encoded(session, "Order", RULES_FORGE_FORMAT_JSON, kOrder,
                                       sizeof(kOrder) - 1, id, "orders", event_time, &result));
  return {result, ruleforge_continuous_result_destroy};
}

double window_price(ruleforge_continuous_result_t result) {
  check_equal(ruleforge_continuous_result_get_output_count(result), 1);
  ruleforge_fact_t fact = nullptr;
  ok(ruleforge_continuous_result_get_output(result, 0, &fact));
  return read_double_field(fact, "total");
}
ruleforge_status_t sample(ruleforge_continuous_session_t session, char const *id,
                          std::string const &device, std::string const &point, int value,
                          ruleforge_continuous_result_t *out) {
  auto json = R"({"device":")" + device + R"(","point":")" + point + R"(","value":)" +
              std::to_string(value) + "}";
  return ruleforge_continuous_push_encoded(session, "Reading", RULES_FORGE_FORMAT_JSON,
                                           json.data(), json.size(), id, "readings", 100, out);
}
double filtered(ruleforge_continuous_session_t session, char const *id,
                std::string const &device, std::string const &point, int value) {
  ruleforge_continuous_result_t raw = nullptr;
  ok(sample(session, id, device, point, value, &raw));
  ContinuousResult result(raw, ruleforge_continuous_result_destroy);
  double total = window_price(raw);
  ok(ruleforge_continuous_acknowledge(session, ruleforge_continuous_result_get_batch_id(raw)));
  return total;
}
} // namespace

suite("Toad script Program C API") {
  it("isolates keyed EMA by tuple and session and refuses a new key without eviction") {
    Fixture f;
    f.prepare_ema();
    f.create();
    ruleforge_stateful_session_t ordinary = nullptr;
    check_equal(ruleforge_program_create_session(f.program, &ordinary),
                RULES_FORGE_ERROR_SESSION_CREATION_FAILED);
    check_null(ordinary);
    auto session = f.continuous_session();
    check_equal(filtered(session, "a", "a:b", "c", 10), 10.0);
    check_equal(filtered(session, "b", "a", "b:c", 70), 70.0);
    check_equal(filtered(session, "c", "a", "c", 30), 30.0);
    check_equal(filtered(session, "d", "a:b", "c", 50), 30.0);
    ruleforge_continuous_result_t rejected = nullptr;
    check_equal(sample(session, "e", "new", "c", 100, &rejected), RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_contains(ruleforge_get_last_error_message(), "State key limit");
    check_null(rejected);
    check_equal(filtered(session, "e", "a", "b:c", 20), 45.0);
    check_equal(filtered(session, "f", "a", "c", 40), 35.0);
    check_equal(filtered(f.continuous_session(), "a", "a", "c", 60), 60.0);
  }
  it("rebuilds keyed results from committed calls when publishing a batch fails") {
    Fixture f;
    f.prepare_ema();
    f.create();
    auto session = f.continuous_session();
    check_equal(filtered(session, "a", "sensor", "temperature", 20), 20.0);
    ruleforge_continuous_result_t raw = nullptr;
    ok(sample(session, "b", "sensor", "temperature", 40, &raw));
    ContinuousResult pending(raw, ruleforge_continuous_result_destroy);
    check_equal(window_price(raw), 30.0);
    ruleforge_continuous_result_t rejected = nullptr;
    check_equal(sample(session, "c", "sensor", "temperature", 90, &rejected),
                RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_contains(ruleforge_get_last_error_message(), "Pending result limit");
    check_null(rejected);
    ruleforge_continuous_metrics_t metrics{};
    ok(ruleforge_continuous_get_metrics(session, &metrics));
    check_equal(metrics.replay_recoveries, 1U);
    check_equal(metrics.accepted_events, 2U);
    ok(ruleforge_continuous_acknowledge(session, ruleforge_continuous_result_get_batch_id(raw)));
    check_equal(filtered(session, "c", "sensor", "temperature", 90), 60.0);
  }
  it("rejects empty key parts and duplicates and starts new generations with empty state") {
    Fixture f;
    f.prepare_ema(R"({"key_parameters":[0,1],"max_keys":1})");
    f.create();
    auto first = f.continuous_session();
    ruleforge_continuous_result_t rejected = nullptr;
    check_not_equal(sample(first, "a", "sensor", "", 10, &rejected), RULES_FORGE_OK);
    check_contains(ruleforge_get_last_error_message(), "Empty state key");
    check_null(rejected);
    check_equal(filtered(first, "a", "sensor", "temp", 20), 20.0);
    check_not_equal(sample(first, "a", "sensor", "temp", 200, &rejected), RULES_FORGE_OK);
    check_null(rejected);
    f.reload();
    check_equal(filtered(f.continuous_session(), "b", "sensor", "temp", 80), 80.0);
    check_equal(filtered(first, "b", "sensor", "temp", 80), 50.0);
  }
  it("bounds retained bytes across keys and releases the previous charge on replacement") {
    Fixture f;
    auto text = f.prepare_ema(R"({"key_parameters":[0,1],"max_keys":12})");
    std::string const budget = R"("retained_bytes":134217728)";
    std::string const input = R"("value_bytes":4194304)";
    text.replace(text.find(budget), budget.size(), R"("retained_bytes":131072)");
    text.replace(text.find(input), input.size(), R"("value_bytes":32768)");
    write("bundle.json", text);
    f.create();
    auto session = f.continuous_session();
    std::string device(16600, 'a');
    for (int i = 0; i < 7; ++i)
      check_equal(filtered(session, std::to_string(i).c_str(), device, std::to_string(i), 10), 10.0);
    ruleforge_continuous_result_t rejected = nullptr;
    check_equal(sample(session, "new", device, "7", 10, &rejected), RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_contains(ruleforge_get_last_error_message(), "State byte limit");
    check_null(rejected);
    check_equal(filtered(session, "new", device, "0", 30), 20.0);
    check_equal(filtered(session, "replace", device, "0", 40), 30.0);
  }
  it("isolates two bindings of the same export and rolls back earlier calls on a script error") {
    Fixture f;
    auto text = f.prepare_ema();
    auto begin = text.find(R"({"name":"pricing.calculate")");
    auto end = text.find(R"({"name":"tax.calculate")");
    auto second = text.substr(begin, end - begin);
    second.replace(second.find("pricing.calculate"), std::strlen("pricing.calculate"), "second.ema");
    text.insert(end, second);
    write("bundle.json", text);
    write("pricing.rfl", R"(
import schema "order.schema"
declare WindowPrice total: double end
rule "Two stages"
when
    $r: Reading() from entry-point "readings"
then
    call "pricing.calculate"($r.device, $r.point, $r.value) into $price
    call "second.ema"($r.device, $r.point, $price.total) into $second
    if ($r.value < 0) {
        call "tax.calculate"($r.value) into $bad
    }
    insert WindowPrice { total = $second.total }
end
)");
    write("tax.toad", R"(function calculate(x) { return "invalid"; };export("calculate");)");
    f.create();
    auto session = f.continuous_session();
    check_equal(filtered(session, "a", "sensor", "temp", 10), 10.0);
    check_equal(filtered(session, "b", "sensor", "temp", 50), 20.0);
    ruleforge_continuous_result_t rejected = nullptr;
    check_not_equal(sample(session, "c", "sensor", "temp", -90, &rejected), RULES_FORGE_OK);
    check_contains(ruleforge_get_last_error_message(), "tax.calculate");
    check_null(rejected);
    check_equal(filtered(session, "c", "sensor", "temp", 70), 35.0);
  }
  it("rejects malformed keyed state and invalid function arity at Program admission") {
    Fixture f;
    for (auto state : {"null", "{}", R"({"key_parameters":[],"max_keys":2})",
                       R"({"key_parameters":[0,1],"max_keys":0})",
                       R"({"key_parameters":[0,0],"max_keys":2})",
                       R"({"key_parameters":[2],"max_keys":2})",
                       R"({"key_parameters":[3],"max_keys":2})",
                       R"({"key_parameters":[0],"max_keys":2,"extra":true})"}) {
      f.prepare_ema(state);
      check_equal(ruleforge_program_create((directory / "bundle.json").string().c_str(), &f.program),
                  RULES_FORGE_ERROR_COMPILATION_FAILED);
      check_null(f.program);
    }
    f.prepare_ema();
    write("pricing.toad", R"(function calculate(d,p,x){return map {total:x};};export("calculate");)");
    check_equal(ruleforge_program_create((directory / "bundle.json").string().c_str(), &f.program),
                RULES_FORGE_ERROR_COMPILATION_FAILED);
    check_null(f.program);
  }
  it("enforces the loop limit of the pinned Toad generation") {
    Fixture f;
    write("pricing.toad", R"(
function calculate(amount) {
    var increments = 5;
    var total = amount;
    while (increments > 0) {
        total = total + 1;
        increments = increments - 1;
    }
    return map {total: total};
};
export("calculate");
)");
    f.create();
    auto original = f.session();
    auto limited = f.bundle;
    limited.replace(limited.find("\"loops\":10000"), std::strlen("\"loops\":10000"), "\"loops\":2");
    write("bundle.json", limited);
    f.reload();
    auto current = f.session();
    auto fact = f.add_order(current);
    int fired = 0;
    check_equal(ruleforge_session_fire_all_rules(current, 10, &fired), RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_contains(ruleforge_get_last_error_message(), "pricing.calculate");
    check_equal(read_double_field(fact, "total"), 0.0);
    check_equal(f.run(original), 40.0);
  }
  it("runs Toad on an event-time window and replays the pinned scripts on backpressure") {
    Fixture f;
    f.create_window_program();
    auto session = f.continuous_session();

    auto later = push_order(session, "later", 200);
    check_equal(ruleforge_continuous_result_get_output_count(later.get()), 0);
    ok(ruleforge_continuous_acknowledge(
        session, ruleforge_continuous_result_get_batch_id(later.get())));
    auto earlier = push_order(session, "earlier", 100);
    check_equal(ruleforge_continuous_result_get_output_count(earlier.get()), 0);

    ruleforge_continuous_result_t watermark = nullptr;
    check_equal(ruleforge_continuous_advance_watermark(session, 201, &watermark),
                RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_null(watermark);
    ruleforge_continuous_metrics_t metrics{};
    ok(ruleforge_continuous_get_metrics(session, &metrics));
    check_equal(metrics.accepted_events, 2U);
    check_equal(metrics.replay_recoveries, 1U);
    check_equal(metrics.pending_result_batches, 1U);
    ok(ruleforge_continuous_acknowledge(
        session, ruleforge_continuous_result_get_batch_id(earlier.get())));

    ok(ruleforge_continuous_advance_watermark(session, 201, &watermark));
    ContinuousResult expired(watermark, ruleforge_continuous_result_destroy);
    check(ruleforge_continuous_result_get_events_expired(expired.get()) >= 1);
    check_equal(window_price(expired.get()), 20.0);
    ok(ruleforge_continuous_acknowledge(
        session, ruleforge_continuous_result_get_batch_id(expired.get())));
  }
  it("keeps continuous sessions owner-thread bound and pinned through Program reload and close") {
    Fixture f;
    f.create_window_program();
    auto first = f.continuous_session();
    ruleforge_continuous_data_bind_stream_t stream = nullptr;
    ok(ruleforge_continuous_stream_create(first, "Order", RULES_FORGE_FORMAT_JSON, "stream",
                                          "orders", 100, &stream));
    std::unique_ptr<ruleforge_continuous_data_bind_stream_handle_s,
                    decltype(&ruleforge_continuous_data_bind_stream_destroy)>
        stream_owner(stream, ruleforge_continuous_data_bind_stream_destroy);
    ruleforge_status_t advance = RULES_FORGE_OK, destroy = RULES_FORGE_OK, feed = RULES_FORGE_OK;
    std::thread other([&] {
      ruleforge_continuous_result_t result = nullptr;
      advance = ruleforge_continuous_advance_watermark(first, 100, &result);
      destroy = ruleforge_continuous_session_destroy(first);
      feed = ruleforge_continuous_data_bind_stream_feed(stream, nullptr, 0);
    });
    other.join();
    check_equal(advance, RULES_FORGE_ERROR_INVALID_ARGUMENT);
    check_equal(destroy, RULES_FORGE_ERROR_INVALID_ARGUMENT);
    check_equal(feed, RULES_FORGE_ERROR_INVALID_ARGUMENT);
    check_equal(ruleforge_continuous_session_destroy(first), RULES_FORGE_ERROR_INVALID_ARGUMENT);
    ok(ruleforge_continuous_data_bind_stream_destroy(stream));
    stream_owner.release();

    write("pricing.toad",
          "function calculate(amount){return map {total:amount+10};};export(\"calculate\");");
    f.reload();
    auto second = f.continuous_session();
    ok(ruleforge_program_close(f.program));
    check_equal(ruleforge_program_destroy(f.program), RULES_FORGE_ERROR_RESOURCE_LIMIT);
    for (auto clocked : {first, second}) {
      ruleforge_continuous_result_t result = nullptr;
      ok(ruleforge_continuous_advance_watermark(clocked, 100, &result));
      ContinuousResult clock(result, ruleforge_continuous_result_destroy);
      check_equal(ruleforge_continuous_result_get_output_count(result), 0);
      ok(ruleforge_continuous_acknowledge(clocked, ruleforge_continuous_result_get_batch_id(result)));
    }
    check_equal(window_price(push_order(first, "old", 100).get()), 20.0);
    check_equal(window_price(push_order(second, "new", 100).get()), 25.0);
  }
  it("computes with two files and writes the result through RHS") {
    Fixture f;
    f.create();
    check_equal(f.run(f.session()), 40.0);
  }
  it("keeps old sessions on their original script generation") {
    Fixture f;
    f.create();
    auto first = f.session();
    write("pricing.toad",
          "function calculate(amount){return map {total:amount+10};};export(\"calculate\");");
    f.reload();
    auto second = f.session();
    check_equal(f.run(first), 40.0);
    check_equal(f.run(second), 50.0);
    check_equal(ruleforge_program_reload(f.program, (directory / "bundle.json").string().c_str()),
                RULES_FORGE_ERROR_RESOURCE_LIMIT);
    ok(ruleforge_session_destroy(first));
    f.sessions[0] = nullptr;
    f.reload();
    check_equal(f.run(f.session()), 50.0);
  }
  it("rejects a malformed candidate while the published generation still works") {
    Fixture f;
    f.create();
    write("pricing.toad", "invalid script {");
    check_equal(ruleforge_program_reload(f.program, (directory / "bundle.json").string().c_str()),
                RULES_FORGE_ERROR_COMPILATION_FAILED);
    check_equal(f.run(f.session()), 40.0);
  }
  it("keeps RFL schema imports inside the Program directory") {
    Fixture f;
    f.create();
    auto outside = directory.parent_path() / "program-external.schema";
    struct Remove {
      std::filesystem::path path;
      ~Remove() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{outside};
    write("../program-external.schema", f.schema);
    auto relative = f.rules;
    relative.replace(relative.find("order.schema"), std::strlen("order.schema"),
                     "../program-external.schema");
    write("pricing.rfl", relative);
    check_equal(ruleforge_program_reload(f.program, (directory / "bundle.json").string().c_str()),
                RULES_FORGE_ERROR_COMPILATION_FAILED);
    check_contains(ruleforge_get_last_error_message(), "Could not resolve DataBind schema import");
    auto absolute = f.rules;
    absolute.replace(absolute.find("order.schema"), std::strlen("order.schema"),
                     outside.generic_string());
    write("pricing.rfl", absolute);
    check_equal(ruleforge_program_reload(f.program, (directory / "bundle.json").string().c_str()),
                RULES_FORGE_ERROR_COMPILATION_FAILED);
    check_equal(f.run(f.session()), 40.0);
  }
  it("rolls back an earlier fact update when a script fails") {
    Fixture f;
    write("pricing.rfl",
          "import schema \"order.schema\"\nrule \"Fail\" when $order: Order(done == false) then "
          "update $order { total = 99 } call \"pricing.calculate\"($order.amount) into $price "
          "update $order {done=true} end\n");
    write("pricing.toad", "function calculate(amount){throw \"failed\";};export(\"calculate\");");
    f.create();
    auto s = f.session();
    ruleforge_fact_t fact = f.add_order(s);
    int fired = 123;
    check_not_equal(ruleforge_session_fire_all_rules(s, 10, &fired), RULES_FORGE_OK);
    check_contains(ruleforge_get_last_error_message(), "pricing.calculate");
    check_equal(read_double_field(fact, "total"), 0.0);
  }
  it("does not retain script globals between computations") {
    Fixture f;
    // Price.total requires a NUMBER even when the counter is mathematically integral.
    write("pricing.toad", "count=0.0;function calculate(amount){count=count+1.0;return map "
                         "{total:count};};export(\"calculate\");");
    f.create();
    auto s = f.session();
    check_equal(f.run(s), 2.0);
    check_equal(f.run(s), 2.0);
  }
  it("requires the owner thread and retains handles after rejected destroy") {
    Fixture f;
    f.create();
    auto s = f.session();
    ruleforge_status_t reset = RULES_FORGE_OK, destroy = RULES_FORGE_OK;
    std::thread other([&] {
      reset = ruleforge_session_reset(s);
      destroy = ruleforge_session_destroy(s);
    });
    other.join();
    check_equal(reset, RULES_FORGE_ERROR_INVALID_ARGUMENT);
    check_equal(destroy, RULES_FORGE_ERROR_INVALID_ARGUMENT);
    ok(ruleforge_program_close(f.program));
    check_equal(ruleforge_program_destroy(f.program), RULES_FORGE_ERROR_RESOURCE_LIMIT);
    ruleforge_stateful_session_t rejected = nullptr;
    check_equal(ruleforge_program_create_session(f.program, &rejected),
                RULES_FORGE_ERROR_INVALID_ARGUMENT);
    check_null(rejected);
    check_equal(f.run(s), 40.0);
  }
  it("rejects CALL through an ordinary KB without a Program") {
    ruleforge_knowledge_base_t kb = nullptr;
    ok(ruleforge_kb_create(&kb));
    auto result = ruleforge_kb_load_rfl(
        kb, "declare Item\namount: double\nend\nrule \"call\"\nwhen\n$item: Item()\nthen\n"
            "call \"pricing.calculate\"($item.amount) into $value\nend\n");
    check_equal(result, RULES_FORGE_ERROR_COMPILATION_FAILED);
    check_contains(ruleforge_get_last_error_message(), "CALL requires a Program");
    ok(ruleforge_kb_destroy(kb));
  }
  it("runs separate owner contexts concurrently across publication") {
    for (int round = 0; round < 16; ++round) {
      Fixture f;
      f.create();
      std::barrier ready(3), published(3);
      std::array<double, 2> answers{};
      std::array<std::string, 2> errors{};
      std::vector<std::thread> workers;
      for (size_t i = 0; i < 2; ++i)
        workers.emplace_back([&, i] {
          ruleforge_stateful_session_t s = nullptr;
          auto created = ruleforge_program_create_session(f.program, &s);
          if (created != RULES_FORGE_OK)
            errors[i] = ruleforge_get_last_error_message();
          ready.arrive_and_wait();
          published.arrive_and_wait();
          if (s) {
            try {
              answers[i] = f.run(s);
            } catch (std::exception const &e) {
              errors[i] = e.what();
            }
            auto closed = ruleforge_session_destroy(s);
            if (closed != RULES_FORGE_OK)
              errors[i] = ruleforge_get_last_error_message();
          }
        });
      ready.arrive_and_wait();
      write("pricing.toad",
            "function calculate(amount){return map {total:amount+10};};export(\"calculate\");");
      auto reloaded =
          ruleforge_program_reload(f.program, (directory / "bundle.json").string().c_str());
      published.arrive_and_wait();
      for (auto &worker : workers)
        worker.join();
      ok(reloaded);
      check(errors[0].empty());
      check(errors[1].empty());
      check_equal(answers[0], 40.0);
      check_equal(answers[1], 40.0);
      check_equal(f.run(f.session()), 50.0);
    }
  }
  it("rejects unknown configuration fields before publication") {
    Fixture f;
    for (auto field : {"\"unknown_setting\":true,", "\"mode\":\"jit\",", "\"mode\":\"interpreter\","}) {
      auto text = f.bundle;
      text.insert(text.find('{') + 1, field);
      write("bundle.json", text);
      check_equal(ruleforge_program_create((directory / "bundle.json").string().c_str(), &f.program),
                  RULES_FORGE_ERROR_COMPILATION_FAILED);
      check_null(f.program);
    }
  }
  it("rejects exponentially expanded signature schemas within a bounded budget") {
    Fixture f;
    std::string schema =
        "schema Shapes [id(1), version(1), byte_order(little)];\nmessage Type0 {double value;}\n";
    for (int n = 1; n <= 17; ++n)
      schema += "message Type" + std::to_string(n) + " { Type" + std::to_string(n - 1) +
                " left; Type" + std::to_string(n - 1) + " right;}\n";
    write("order.schema", schema);
    auto bundle = f.bundle;
    auto position = bundle.find("\"result\":\"Price\"");
    bundle.replace(position, std::string("\"result\":\"Price\"").size(), "\"result\":\"Type17\"");
    write("bundle.json", bundle);
    check_equal(ruleforge_program_create((directory / "bundle.json").string().c_str(), &f.program),
                RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_null(f.program);
  }
  it("enforces session capacity without losing rejected ownership") {
    Fixture f;
    auto text = f.bundle;
    auto position = text.find("\"max_sessions\":8");
    text.replace(position, std::string("\"max_sessions\":8").size(), "\"max_sessions\":1");
    write("bundle.json", text);
    f.create();
    auto first = f.session();
    ruleforge_stateful_session_t rejected = nullptr;
    check_equal(ruleforge_program_create_session(f.program, &rejected),
                RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_null(rejected);
    ok(ruleforge_session_destroy(first));
    f.sessions[0] = nullptr;
    check_equal(f.run(f.session()), 40.0);
  }
  it("propagates a call step limit through the C API") {
    Fixture f;
    auto text = f.bundle;
    auto position = text.find("\"steps\":100000");
    text.replace(position, std::string("\"steps\":100000").size(), "\"steps\":1");
    write("bundle.json", text);
    f.create();
    auto s = f.session();
    ruleforge_fact_t fact = f.add_order(s);
    int fired = 0;
    check_equal(ruleforge_session_fire_all_rules(s, 10, &fired), RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_equal(read_double_field(fact, "total"), 0.0);
  }
  it("bounds all copied results within one RHS rather than resetting per CALL") {
    Fixture f;
    auto text = f.bundle;
    auto position = text.find("\"value_bytes\":4194304");
    // Price has two owned value nodes plus the five-byte "total" key. Leave
    // one byte less than another scalar result, using this build's ABI sizes.
    text.replace(position, std::string("\"value_bytes\":4194304").size(),
                 "\"value_bytes\":" + std::to_string(3 * sizeof(ConstraintValue) + 4));
    write("bundle.json", text);
    write("pricing.rfl", "import schema \"order.schema\"\nrule \"One\"\nwhen\n$order: Order(done "
                         "== false)\nthen\ncall \"pricing.calculate\"($order.amount) into "
                         "$price\nupdate $order {total=$price.total,done=true}\nend\n");
    f.create();
    check_equal(f.run(f.session()), 20.0);
    write("pricing.rfl", f.rules);
    f.reload();
    auto s = f.session();
    ruleforge_fact_t fact = f.add_order(s);
    int fired = 0;
    check_equal(ruleforge_session_fire_all_rules(s, 10, &fired), RULES_FORGE_ERROR_RESOURCE_LIMIT);
    check_equal(read_double_field(fact, "total"), 0.0);
  }
  it("rejects a wrong result type and rolls back previous commands") {
    Fixture f;
    write("pricing.toad",
          "function calculate(amount){return map {total:\"bad\"};};export(\"calculate\");");
    f.create();
    auto s = f.session();
    ruleforge_fact_t fact = f.add_order(s);
    int fired = 0;
    check_not_equal(ruleforge_session_fire_all_rules(s, 10, &fired), RULES_FORGE_OK);
    check_equal(read_double_field(fact, "total"), 0.0);
  }
}
