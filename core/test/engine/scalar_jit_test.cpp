#include "rfl_parser.hpp"
#include "runtime/stateful_session.hpp"
#include "diagnostics/exceptions.hpp"
#include "test_helpers.hpp"
#include <tinytest.hpp>
#include <limits>
#include <set>
#include <cstdlib>
#include <cstring>
#include <string_view>

suite("MIR expressions in the rule engine") {
    it("keeps shadowed loop declarations and enclosing match identities distinct") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Seed value: long end
            declare Other value: long end
            declare Third value: long end
            declare Output value: long end
            rule "LexicalSlots" when $x: Seed() $b: Other() $c: Third()
            then
                for $x in ($b) {
                    insert Output {value = $x.value}
                    for $x in ($c) {
                        insert Output {value = $x.value + 1}
                    }
                    insert Output {value = $x.value + 2}
                }
                insert Output {value = $x.value}
            end
            query "Outputs" $o: Output() end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        auto session = kb->create_session();
        auto* a = session->create_fact("Seed");
        a->fields["value"] = int64_t{10};
        session->add_fact(a);
        auto* b = session->create_fact("Other");
        b->fields["value"] = int64_t{20};
        session->add_fact(b);
        auto* c = session->create_fact("Third");
        c->fields["value"] = int64_t{30};
        session->add_fact(c);
        check_equal(session->fire_all_rules(), 1);
        auto outputs = session->execute_query("Outputs");
        check(outputs.success());
        check_equal(outputs.size(), size_t{4});
        std::set<int64_t> seen;
        for (auto row : outputs)
            seen.insert(row.getFieldAs<int64_t>("$o", "value").value());
        check_equal(seen.size(), size_t{4});
        check(seen.contains(10));
        check(seen.contains(20));
        check(seen.contains(31));
        check(seen.contains(22));
    }

    it("reads branch-specific inline fields and fact slots in one shared RHS plan") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Item mode: long leftValue: long rightValue: long end
            declare Marker value: long end
            declare Output direct: long computed: long owner: long end
            rule "BranchSlots" when
                $a: Item(mode == 1, $v: leftValue)
                $b: Marker()
            or
                $b: Marker()
                $a: Item(mode == 2, $v: rightValue)
            then
                insert Output { direct = $v, computed = $v + 1, owner = $a.mode }
            end
            query "Outputs" $o: Output() end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        auto session = kb->create_session();
        auto* marker = session->create_fact("Marker");
        marker->fields["value"] = int64_t{99};
        session->add_fact(marker);
        for (int64_t mode : {1, 2}) {
            auto* item = session->create_fact("Item");
            item->fields["mode"] = mode;
            item->fields["leftValue"] = mode * 10;
            item->fields["rightValue"] = mode * 100;
            session->add_fact(item);
        }
        check_equal(session->fire_all_rules(), 2);
        auto outputs = session->execute_query("Outputs");
        check(outputs.success());
        check_equal(outputs.size(), size_t{2});
        std::set<int64_t> seen;
        for (auto row : outputs) {
            auto owner = row.getFieldAs<int64_t>("$o", "owner").value();
            auto direct = row.getFieldAs<int64_t>("$o", "direct").value();
            auto computed = row.getFieldAs<int64_t>("$o", "computed").value();
            check(owner == 1 || owner == 2);
            check_equal(direct, owner == 1 ? int64_t{10} : int64_t{200});
            check_equal(computed, direct + 1);
            seen.insert(owner);
        }
        check_equal(seen.size(), size_t{2});
    }

    it("evaluates shared constraint IR in alpha and correlated beta matching") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Threshold value: long end
            declare Item value: long name: String end
            declare Marker value: long end
            rule "Computed" when
                $t: Threshold()
                $i: Item(value >= 1+2*3 && value > $t.value-1 && name == "$literal")
            then insert Marker { value = $i.value } end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        auto session = kb->create_session();
        auto* threshold = session->create_fact("Threshold");
        threshold->fields["value"] = int64_t{7};
        session->add_fact(threshold);
        for (int64_t value : {6, 7, 8}) {
            auto* item = session->create_fact("Item");
            item->fields["value"] = value;
            item->fields["name"] = std::string(value == 8 ? "other" : "$literal");
            session->add_fact(item);
        }
        check_equal(session->fire_all_rules(), 1);
        check_equal(session->get_fact_count(), 5u);
    }

    it("executes token-parsed eval with subtraction and literal dollar strings") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Item value: long end
            declare Marker value: long end
            rule "EvalIR" when $i: Item()
                eval($i.value-1 == 41 && "$literal" == "$literal")
            then insert Marker { value = $i.value } end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        auto session = kb->create_session();
        for (int64_t value : {41, 42, 43}) {
            auto* item = session->create_fact("Item");
            item->fields["value"] = value;
            session->add_fact(item);
        }
        check_equal(session->fire_all_rules(), 1);
        check_equal(session->get_fact_count(), 4u);
    }

    it("passes structured literals, field references and MIR arguments to a native eval predicate") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Item value: long end
            declare Marker value: long end
            rule "NativeEvalIR" when $i: Item()
                eval(native.inspect($i.value, "$literal\n", $i.value-1))
            then insert Marker { value = $i.value } end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        int calls = 0;
        kb->register_native_predicate("inspect",
            [](void* context, int argc, char const** argv, char** out) -> int {
                ++*static_cast<int*>(context);
                if (argc != 3) return 1;
                bool const accepted = std::string_view(argv[0]) == "42"
                    && std::string_view(argv[1]) == "$literal\n"
                    && std::string_view(argv[2]) == "41.000000";
                auto const* text = accepted ? "true" : "false";
                size_t const length = std::strlen(text) + 1;
                *out = static_cast<char*>(std::malloc(length));
                if (!*out) return 1;
                std::memcpy(*out, text, length);
                return 0;
            }, &calls);
        auto session = kb->create_session();
        for (int64_t value : {40, 42}) {
            auto* item = session->create_fact("Item");
            item->fields["value"] = value;
            session->add_fact(item);
        }
        check_equal(session->fire_all_rules(), 1);
        check_equal(session->get_fact_count(), 3u);
        check_equal(calls, 2);
    }

    it("requires reset after synchronous or batched propagation fails") {
        for (bool batch : {false, true}) {
            ParsingResult parsed;
            auto kb = build_knowledge_base(R"(
                declare Item value: long end
                declare Marker value: long end
                rule "Divide" when $i: Item() eval(100 / $i.value > 1)
                    then insert Marker { value = $i.value } end
            )", parsed);
            if (!parsed.success) throw_parse_failure(parsed);
            auto session = kb->create_session();
            auto* invalid = session->create_fact("Item");
            invalid->fields["value"] = int64_t{0};
            check_throws_as(([&] {
                if (batch) session->add_facts(std::vector<Fact*>{invalid});
                else session->add_fact(invalid);
                session->fire_all_rules();
            }()), std::domain_error);
            check_false(session->is_consistent());
            check_throws_as(session->fire_all_rules(), SessionInconsistentException);
            check_throws_as(session->add_fact(invalid), SessionInconsistentException);
            check_throws_as(session->execute_query("unused"), SessionInconsistentException);
            session->reset();
            check_true(session->is_consistent());
            auto* valid = session->create_fact("Item");
            valid->fields["value"] = int64_t{10};
            session->add_fact(valid);
            check_equal(session->fire_all_rules(), 1);
        }
    }
    it("writes exact arithmetic results through the existing RHS transaction") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Item base: long value: long done: boolean end
            rule "Compute" when $i: Item(done == false) then
                update $i { value = $i.base + 2, done = true }
            end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        auto session = kb->create_session();
        auto* item = session->create_fact("Item");
        item->fields["base"] = int64_t{9007199254740993};
        item->fields["value"] = int64_t{0};
        item->fields["done"] = false;
        session->add_fact(item);
        check_equal(session->fire_all_rules(), 1);
        auto result = item->get_field("value");
        check_equal(std::get<int64_t>(*result), int64_t{9007199254740995});
    }
    it("rolls back an earlier write when native arithmetic overflows") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Item base: long value: long end
            rule "Overflow" when $i: Item() then
                update $i { value = 99 }
                update $i { value = $i.base * 3 }
            end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        auto session = kb->create_session();
        auto* item = session->create_fact("Item");
        item->fields["base"] = std::numeric_limits<int64_t>::max();
        item->fields["value"] = int64_t{7};
        session->add_fact(item);
        check_throws_as(session->fire_all_rules(), std::runtime_error);
        auto result = item->get_field("value");
        check_equal(std::get<int64_t>(*result), int64_t{7});
        check_true(session->is_consistent());
    }
    it("uses native short circuit branches in RETE eval predicates") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Item value: long end
            declare Marker value: long end
            rule "Guarded" when $i: Item()
                eval($i.value != 0 && 100 / $i.value > 3)
            then insert Marker { value = $i.value } end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        auto session = kb->create_session();
        for (int64_t value : {0, 10, 50}) {
            auto* item = session->create_fact("Item");
            item->fields["value"] = value;
            session->add_fact(item);
        }
        check_equal(session->fire_all_rules(), 1);
        check_equal(session->get_fact_count(), 4u);
    }
    it("compiles correlated arithmetic constraints before publishing the network") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Threshold value: long end
            declare Item value: long end
            declare Marker value: long end
            rule "Correlated" when $t: Threshold()
                $i: Item(value > ($t.value + 2))
            then insert Marker { value = $i.value } end
        )", parsed);
        if (!parsed.success) throw_parse_failure(parsed);
        auto session = kb->create_session();
        auto* threshold = session->create_fact("Threshold");
        threshold->fields["value"] = int64_t{9007199254740993};
        session->add_fact(threshold);
        auto* item = session->create_fact("Item");
        item->fields["value"] = int64_t{9007199254740996};
        session->add_fact(item);
        check_equal(session->fire_all_rules(), 1);
    }
    it("rejects an unsupported expression while loading rules") {
        ParsingResult parsed;
        auto kb = build_knowledge_base(R"(
            declare Item value: long end
            rule "Unsupported" when $i: Item() then
                update $i { value = unknownfunc($i.value) }
            end
        )", parsed);
        check_false(parsed.success);
        check_null(kb.get());
        check_false(parsed.errors.empty());
    }
}
