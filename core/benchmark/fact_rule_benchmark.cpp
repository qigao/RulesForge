// Fact/Rule Interaction Benchmarks
//
// Benchmarks for fact-rule interaction patterns:
// 1. Rule complexity impact on firing
// 2. Rule count scaling on firing
// 3. Incremental insert + fire (streaming)
// 4. Fact retraction throughput and latency

#include "tinytest.hpp"
#include "rfl_frontend.hpp"
#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"
#include "execution/rhs_executor.hpp"
#include <cmeta/data_reflect.h>

#include <algorithm>
#include <chrono>
#include <random>
#include <sstream>
#include <vector>

using Clock = std::chrono::high_resolution_clock;
using Microseconds = std::chrono::microseconds;
static constexpr size_t kBenchmarkSamples = 10;

struct BenchNativeTick {
    int64_t id;
    int64_t value;
};

cmeta_reflect_value(BenchNativeTick, "benchmark.BenchNativeTick",
    cmeta_data_field(int64_t, id, &cmeta_data_int64, &cmeta_type_int64)
    cmeta_data_field(int64_t, value, &cmeta_data_int64, &cmeta_type_int64)
);

static std::string generate_rules(int count, std::string const& fact_type = "TestFact") {
    std::ostringstream oss;
    oss << "package benchmark\n\n";
    oss << "declare " << fact_type << " id: int, value: int, category: String end\n";
    oss << "declare Result ruleId: int, factId: int end\n\n";

    for (int i = 0; i < count; ++i) {
        oss << "rule \"Rule_" << i << "\" when $f : " << fact_type
            << "(value >= " << (i % 100) << " && value < " << ((i % 100) + 10) << ") then end\n";
    }
    return oss.str();
}

static std::vector<std::shared_ptr<Fact>> create_facts(int count, std::string const& type = "benchmark.TestFact") {
    std::vector<std::shared_ptr<Fact>> facts;
    facts.reserve(count);

    std::mt19937 gen(42);
    std::uniform_int_distribution<> value_dist(0, 109);
    std::vector<std::string> categories = {"A", "B", "C", "D", "E"};

    for (int i = 0; i < count; ++i) {
        auto fact = std::make_shared<Fact>();
        fact->type = type;
        fact->fields["id"] = (int64_t)i;
        fact->fields["value"] = (int64_t)value_dist(gen);
        fact->fields["category"] = categories[i % categories.size()];
        facts.push_back(fact);
    }
    return facts;
}

template <typename T>
static T percentile(std::vector<T> data, double p) {
    if (data.empty()) return T{};
    size_t idx = static_cast<size_t>(p * (data.size() - 1));
    std::nth_element(data.begin(), data.begin() + idx, data.end());
    return data[idx];
}

static std::shared_ptr<KnowledgeBase> build_simple_kb() {
    std::string drl = R"(
package benchmark
declare TestFact id: int, value: int, category: String end
rule "Simple Match" when $f : TestFact(value > 50) then end
)";
    ParsingResult result;
    auto kb = build_knowledge_base(drl, result);
    if (!result.success) throw std::runtime_error("Failed to build KB");
    return kb;
}

static std::string simple_drl() {
    return R"(
package benchmark
declare TestFact id: int, value: int, category: String end
rule "Simple Match" when $f : TestFact(value > 50) then end
)";
}

static std::shared_ptr<KnowledgeBase> build_expression_kb() {
    std::string drl = R"(
package benchmark
declare Order id: int, amount: double, base: double end
rule "Expression Match" when Order(amount > ($base * 1.2)) then end
)";
    ParsingResult result;
    auto kb = build_knowledge_base(drl, result);
    if (!result.success) throw std::runtime_error("Failed to build expression KB");
    return kb;
}

static std::shared_ptr<KnowledgeBase> build_rhs_kb() {
    std::string drl = R"(
package benchmark
declare TestFact id: int, value: int, category: String end
declare Result factId: int, bucket: String end
rule "Insert Result" when $f : TestFact(value > 50) then insert Result { factId = $f.id, bucket = $f.category } end
)";
    ParsingResult result;
    auto kb = build_knowledge_base(drl, result);
    if (!result.success) throw std::runtime_error("Failed to build RHS KB");
    return kb;
}

static std::vector<std::shared_ptr<Fact>> create_order_facts(int count) {
    std::vector<std::shared_ptr<Fact>> facts;
    facts.reserve(count);
    for (int i = 0; i < count; ++i) {
        auto fact = std::make_shared<Fact>();
        fact->type = "benchmark.Order";
        fact->fields["id"] = static_cast<int64_t>(i);
        fact->fields["amount"] = static_cast<double>((i % 200) + 1);
        fact->fields["base"] = 100.0;
        facts.push_back(fact);
    }
    return facts;
}

static std::vector<std::shared_ptr<Fact>> create_processed_facts(int count) {
    std::vector<std::shared_ptr<Fact>> facts;
    facts.reserve(count);
    for (int i = 0; i < count; ++i) {
        auto fact = std::make_shared<Fact>();
        fact->type = "benchmark.ProcessedFact";
        fact->fields["factId"] = static_cast<int64_t>(i * 2);
        facts.push_back(std::move(fact));
    }
    return facts;
}

static std::string decision_table_csv() {
    return R"CSV(PACKAGE,benchmark.dt
DECLARE,Customer,"name: String, balance: double, status: String"
DECLARE,Offer,"message: String"
QUERY,find_offers() returns ($o: Offer),$o: Offer()
,CONDITION: Customer(balance > $1),"CONDITION: Customer(status == ""$1"")","ACTION: insert Offer { message = ""$1"" }",Salience
High Balance Offer,5000,*,High balance,10
Gold Status Offer,*,GOLD,Gold status,20
)CSV";
}

suite("Fact/Rule Benchmarks") {
    group("Runtime Migration Baselines") {
        bench("benchmarks KB build and session creation") {
            std::string drl = simple_drl();
            auto kb = build_simple_kb();

            benchmark("build simple KB x100", kBenchmarkSamples, 100.0) {
                for (int i = 0; i < 100; ++i) {
                    ParsingResult result;
                    auto built = build_knowledge_base(drl, result);
                    if (!result.success || !built) {
                        throw std::runtime_error("Failed to build simple KB");
                    }
                }
            }

            benchmark("create session x10K", kBenchmarkSamples, 10000.0) {
                for (int i = 0; i < 10000; ++i) {
                    auto session = kb->create_session();
                    if (!session) {
                        throw std::runtime_error("Failed to create session");
                    }
                }
            }
        }

        bench("benchmarks expression and RHS-heavy firing") {
            constexpr int kFiringFactCount = 1000;
            constexpr int kMemoryFactCount = 2000;

            auto expression_kb = build_expression_kb();
            auto rhs_kb = build_rhs_kb();
            auto orders = create_order_facts(kFiringFactCount);
            auto facts = create_facts(kFiringFactCount);

            benchmark("fire 1K alpha expression facts", kBenchmarkSamples,
                      static_cast<double>(kFiringFactCount)) {
                auto s = expression_kb->create_session();
                s->add_facts(orders);
                s->fire_all_rules();
            }

            rulesforge::rhs_prof::reset_stats();
            benchmark("fire 1K RHS insert facts", kBenchmarkSamples,
                      static_cast<double>(kFiringFactCount)) {
                auto s = rhs_kb->create_session();
                s->add_facts(facts);
                s->fire_all_rules();
            }
            {
                auto st = rulesforge::rhs_prof::get_stats();
                uint64_t const activations = st.cpp_action_plan_exec_count > 0
                    ? st.cpp_action_plan_exec_count : 1;
                printf("\n--- RHS insert prof  [iters=%d  samples=%d  activations=%llu] ---\n",
                       kFiringFactCount, (int)kBenchmarkSamples,
                       (unsigned long long)st.cpp_action_plan_exec_count);
                printf("  insert_action_us             = %llu  (%.2f us/activation)\n",
                       (unsigned long long)st.insert_action_us,
                       (double)st.insert_action_us / activations);
                printf("  evaluate_assignment_us       = %llu  (%.2f us/activation)\n",
                       (unsigned long long)st.evaluate_assignment_us,
                       (double)st.evaluate_assignment_us / activations);
                printf("  condition_eval_us            = %llu\n",
                       (unsigned long long)st.condition_eval_us);
                printf("  cpp_action_exec / error      = %llu / %llu\n",
                       (unsigned long long)st.cpp_action_plan_exec_count,
                       (unsigned long long)st.cpp_action_plan_error_count);
                printf("  expr_exec / error            = %llu / %llu\n",
                       (unsigned long long)st.expression_exec_count,
                       (unsigned long long)st.expression_error_count);
                printf("---\n");
                fflush(stdout);
            }

            auto many_facts = create_facts(kMemoryFactCount);
            benchmark("session memory metrics after 2K facts", kBenchmarkSamples,
                      static_cast<double>(kMemoryFactCount)) {
                auto s = rhs_kb->create_session();
                s->add_facts(many_facts);
                s->fire_all_rules();
                auto metrics = s->get_metrics();
                if (metrics.memory_max_bytes == 0) {
                    throw std::runtime_error("Session memory max should be non-zero");
                }
                volatile auto used = metrics.memory_used_bytes;
                volatile auto percent = metrics.memory_usage_percent;
                (void)used;
                (void)percent;
            }
        }
    }

    group("Decision Table Baselines") {
        bench("benchmarks decision-table parse and compile") {
            auto csv = decision_table_csv();

            benchmark("decision table parse+compile x100", kBenchmarkSamples, 100.0) {
                for (int i = 0; i < 100; ++i) {
                    auto result = rulesforge::compile_decision_table_frontend(
                        csv, "fact_rule_benchmark_decision_table.csv");
                    if (!result.ok || result.state.parsed_rules.empty()) {
                        throw std::runtime_error("Failed to compile decision table");
                    }
                }
            }
        }
    }

    group("Rule Complexity vs Firing") {
        bench("benchmarks firing cost by rule complexity") {
            constexpr int kComplexityFactCount = 1000;

            // Simple: single field condition
            std::string drl_simple = R"(
package benchmark
declare TestFact id: int, value: int, category: String end
rule "Simple" when $f : TestFact(value > 50) then end
)";
            // Medium: multiple field conditions
            std::string drl_medium = R"(
package benchmark
declare TestFact id: int, value: int, category: String end
rule "Medium" when $f : TestFact(value > 20 && value < 80 && category == "A") then end
)";
            // Complex: cross-fact join with not pattern
            std::string drl_complex = R"(
package benchmark
declare TestFact id: int, value: int, category: String end
declare ProcessedFact factId: int end
rule "Complex"
when
    $f : TestFact(value > 50)
    not ProcessedFact(factId == $f.id)
then
end
)";

            ParsingResult result;
            auto kb_simple = build_knowledge_base(drl_simple, result);
            check(result.success);
            auto kb_medium = build_knowledge_base(drl_medium, result);
            check(result.success);
            auto kb_complex = build_knowledge_base(drl_complex, result);
            check(result.success);

            auto facts = create_facts(kComplexityFactCount);
            auto processed_facts = create_processed_facts(kComplexityFactCount / 2);

            benchmark("fire 1K simple rule", kBenchmarkSamples,
                      static_cast<double>(kComplexityFactCount)) {
                auto s = kb_simple->create_session();
                s->add_facts(facts);
                s->fire_all_rules();
            }

            benchmark("fire 1K medium rule", kBenchmarkSamples,
                      static_cast<double>(kComplexityFactCount)) {
                auto s = kb_medium->create_session();
                s->add_facts(facts);
                s->fire_all_rules();
            }

            benchmark("fire 1K complex rule", kBenchmarkSamples,
                      static_cast<double>(kComplexityFactCount)) {
                auto s = kb_complex->create_session();
                s->add_facts(processed_facts);
                s->add_facts(facts);
                s->fire_all_rules();
            }
        }
    }

    group("Rule Count vs Firing") {
        bench("fire with 10 rules") {
            ParsingResult result;
            auto kb = build_knowledge_base(generate_rules(10), result);
            check(result.success);
            auto facts = create_facts(1000);

            benchmark("fire 1K facts / 10 rules", kBenchmarkSamples, 1000.0) {
                auto s = kb->create_session();
                s->add_facts(facts);
                s->fire_all_rules();
            }
        }

        bench("fire with 50 rules") {
            ParsingResult result;
            auto kb = build_knowledge_base(generate_rules(50), result);
            check(result.success);
            auto facts = create_facts(1000);

            benchmark("fire 1K facts / 50 rules", kBenchmarkSamples, 1000.0) {
                auto s = kb->create_session();
                s->add_facts(facts);
                s->fire_all_rules();
            }
        }

        bench("fire with 100 rules") {
            ParsingResult result;
            auto kb = build_knowledge_base(generate_rules(100), result);
            check(result.success);
            auto facts = create_facts(1000);

            benchmark("fire 1K facts / 100 rules", kBenchmarkSamples, 1000.0) {
                auto s = kb->create_session();
                s->add_facts(facts);
                s->fire_all_rules();
            }
        }

        bench("fire with 500 rules") {
            ParsingResult result;
            auto kb = build_knowledge_base(generate_rules(500), result);
            check(result.success);
            auto facts = create_facts(200);

            benchmark("fire 200 facts / 500 rules", kBenchmarkSamples, 200.0) {
                auto s = kb->create_session();
                s->add_facts(facts);
                s->fire_all_rules();
            }
        }

        bench("fire with 1000 rules") {
            ParsingResult result;
            auto kb = build_knowledge_base(generate_rules(1000), result);
            check(result.success);
            auto facts = create_facts(100);

            benchmark("fire 100 facts / 1000 rules", kBenchmarkSamples, 100.0) {
                auto s = kb->create_session();
                s->add_facts(facts);
                s->fire_all_rules();
            }
        }
    }

    group("Incremental Insert + Fire") {
        bench("benchmarks streaming insert-fire pattern") {
            auto kb = build_simple_kb();
            auto facts = create_facts(10000);

            benchmark("stream 1K insert+fire", kBenchmarkSamples, 1000.0) {
                auto s = kb->create_session();
                for (int i = 0; i < 1000; ++i) {
                    s->add_fact(facts[i]);
                    s->fire_all_rules();
                }
            }

            benchmark("stream 10K insert+fire", kBenchmarkSamples, 10000.0) {
                auto s = kb->create_session();
                for (int i = 0; i < 10000; ++i) {
                    s->add_fact(facts[i]);
                    s->fire_all_rules();
                }
            }
        }

        bench("measures per-op latency for streaming") {
            try {
                auto kb = build_simple_kb();

                constexpr int N = 500;
                std::vector<int64_t> insert_us, fire_us;
                insert_us.reserve(N);
                fire_us.reserve(N);

                auto session = kb->create_session();
                for (int i = 0; i < N; ++i) {
                    auto fact = std::make_shared<Fact>();
                    fact->type = "benchmark.TestFact";
                    fact->fields["id"] = (int64_t)i;
                    fact->fields["value"] = (int64_t)(i % 110);
                    fact->fields["category"] = std::string("A");

                    auto t0 = Clock::now();
                    session->add_fact(fact);
                    auto t1 = Clock::now();
                    session->fire_all_rules();
                    auto t2 = Clock::now();

                    insert_us.push_back(std::chrono::duration_cast<Microseconds>(t1 - t0).count());
                    fire_us.push_back(std::chrono::duration_cast<Microseconds>(t2 - t1).count());
                }

                info("Stream insert (us): p50=%lld p95=%lld p99=%lld",
                     (long long)percentile(insert_us, 0.50),
                     (long long)percentile(insert_us, 0.95),
                     (long long)percentile(insert_us, 0.99));

                info("Stream fire (us): p50=%lld p95=%lld p99=%lld",
                     (long long)percentile(fire_us, 0.50),
                     (long long)percentile(fire_us, 0.95),
                     (long long)percentile(fire_us, 0.99));

                check_less(percentile(insert_us, 0.99), 10000);
                check_less(percentile(fire_us, 0.99), 50000);
            } catch (std::exception const& e) {
                info("EXCEPTION: %s", e.what());
                check(false);
            }
        }
    }

    group("Fact Retraction") {
        bench("benchmarks retract throughput") {
            auto kb = build_simple_kb();
            auto facts_1k = create_facts(1000);
            auto facts_10k = create_facts(10000);

            benchmark("retract 1K facts", kBenchmarkSamples, 1000.0) {
                auto s = kb->create_session();
                s->add_facts(facts_1k);
                s->fire_all_rules();
                for (auto& f : facts_1k) {
                    s->retract_fact(f);
                }
                s->fire_all_rules();
            }

            benchmark("retract 10K facts", kBenchmarkSamples, 10000.0) {
                auto s = kb->create_session();
                s->add_facts(facts_10k);
                s->fire_all_rules();
                for (auto& f : facts_10k) {
                    s->retract_fact(f);
                }
                s->fire_all_rules();
            }
        }

        bench("measures retract latency percentiles") {
            auto kb = build_simple_kb();
            auto session = kb->create_session();
            auto facts = create_facts(1000);
            session->add_facts(facts);
            session->fire_all_rules();

            std::vector<int64_t> retract_us;
            retract_us.reserve(facts.size());

            for (auto& f : facts) {
                auto t0 = Clock::now();
                session->retract_fact(f);
                auto t1 = Clock::now();
                retract_us.push_back(std::chrono::duration_cast<Microseconds>(t1 - t0).count());
            }

            info("Retract (us): p50=%lld p95=%lld p99=%lld",
                 (long long)percentile(retract_us, 0.50),
                 (long long)percentile(retract_us, 0.95),
                 (long long)percentile(retract_us, 0.99));

            check_less(percentile(retract_us, 0.99), 10000);
        }
    }

    group("PHREAK & Native CMeta Baselines") {
        bench("benchmarks native CMeta zero-serialization ingestion") {
            std::string drl = R"(
                rule "NativeHot"
                    when
                        $t : BenchNativeTick(value > 50)
                    then
                end
            )";
            ParsingResult parsed;
            auto kb = build_knowledge_base(
                drl, parsed, "native_bench.rfl", true, {},
                {cmeta_reflected_data(BenchNativeTick)});
            check(parsed.success);
            auto const* td = kb->type_catalog().find_by_name("BenchNativeTick");
            check(td != nullptr);
            uint32_t const tick_tid = td->type_id;

            constexpr int kCount = 1000;
            std::vector<BenchNativeTick> ticks(kCount);
            for (int i = 0; i < kCount; ++i) {
                ticks[i] = BenchNativeTick{static_cast<int64_t>(i), static_cast<int64_t>(i % 110)};
            }

            benchmark("native CMeta insert+fire 1K", kBenchmarkSamples,
                      static_cast<double>(kCount)) {
                auto s = kb->create_session();
                for (auto const& t : ticks) {
                    s->insert_cmeta(tick_tid, &t, sizeof(t));
                }
                s->fire_all_rules();
            }

            benchmark("native CMeta insert_batch+fire 1K", kBenchmarkSamples,
                      static_cast<double>(kCount)) {
                auto s = kb->create_session();
                s->insert_cmeta_batch(tick_tid, ticks.data(), sizeof(BenchNativeTick), ticks.size());
                s->fire_all_rules();
            }
        }

        bench("benchmarks PHREAK lazy unlinked join, multi-group, and coalescing") {
            // 1. Unlinked 3-way join: 500 A + 500 B, 0 C -> ZERO Beta joins
            std::string drl_unlinked = R"(
                declare A k: Integer end
                declare B k: Integer end
                declare C k: Integer end
                rule "ThreeWay"
                    when
                        $a: A()
                        $b: B(k == $a.k)
                        $c: C(k == $a.k)
                    then
                end
            )";
            ParsingResult parsed;
            auto kb_unlinked = build_knowledge_base(drl_unlinked, parsed);
            check(parsed.success);

            constexpr int kHalf = 500;
            std::vector<std::shared_ptr<Fact>> ab_facts;
            ab_facts.reserve(kHalf * 2);
            for (int i = 0; i < kHalf; ++i) {
                auto a = std::make_shared<Fact>(); a->type = "A"; a->fields["k"] = static_cast<int64_t>(i);
                auto b = std::make_shared<Fact>(); b->type = "B"; b->fields["k"] = static_cast<int64_t>(i);
                ab_facts.push_back(std::move(a));
                ab_facts.push_back(std::move(b));
            }

            benchmark("PHREAK unlinked 3-way join (500 A + 500 B)", kBenchmarkSamples,
                      static_cast<double>(kHalf * 2)) {
                auto s = kb_unlinked->create_session();
                s->add_facts(ab_facts);
                s->fire_all_rules();
            }

            // 2. Multi-group lazy firing: 10 groups with 2-way joins, only MAIN focused
            std::ostringstream oss;
            oss << "declare A k: Integer end\ndeclare B k: Integer end\n";
            oss << "rule \"MainJoin\" when $a: A() $b: B(k == $a.k) then end\n";
            for (int g = 1; g < 10; ++g) {
                oss << "rule \"GroupJoin_" << g << "\" agenda-group \"g" << g
                    << "\" when $a: A() $b: B(k == $a.k) then end\n";
            }
            auto kb_groups = build_knowledge_base(oss.str(), parsed);
            check(parsed.success);

            benchmark("PHREAK 10-group join (1 focused, 1K facts)", kBenchmarkSamples,
                      static_cast<double>(kHalf * 2)) {
                auto s = kb_groups->create_session();
                s->add_facts(ab_facts);
                s->fire_all_rules();
            }

            // 3. Transient INSERT + DELETE coalescing before fire_all_rules
            std::string drl_join = R"(
                declare A k: Integer end
                declare B k: Integer end
                rule "JoinAB"
                    when
                        $a: A()
                        $b: B(k == $a.k)
                    then
                end
            )";
            auto kb_join = build_knowledge_base(drl_join, parsed);
            check(parsed.success);

            std::vector<std::shared_ptr<Fact>> a_facts, b_facts;
            a_facts.reserve(kHalf);
            b_facts.reserve(kHalf);
            for (int i = 0; i < kHalf; ++i) {
                auto a = std::make_shared<Fact>(); a->type = "A"; a->fields["k"] = static_cast<int64_t>(i);
                auto b = std::make_shared<Fact>(); b->type = "B"; b->fields["k"] = static_cast<int64_t>(i);
                a_facts.push_back(std::move(a));
                b_facts.push_back(std::move(b));
            }

            benchmark("PHREAK transient INSERT+DELETE coalescing (500 pairs)", kBenchmarkSamples,
                      static_cast<double>(kHalf)) {
                auto s = kb_join->create_session();
                s->add_facts(a_facts);
                s->add_facts(b_facts);
                for (auto& b : b_facts) {
                    s->retract_fact(b.get());
                }
                s->fire_all_rules();
            }
        }
    }
}
