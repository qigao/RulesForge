#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"
#include "test_helpers.hpp"
#include "tinytest.hpp"

#include <cmeta/data_reflect.h>

// Native POD C/C++ struct reflected via CMeta 0.1.18.
struct PersonNative {
    int32_t age;
    double score;
};

cmeta_reflect_value(PersonNative, "test.PersonNative",
    cmeta_field(int32_t, age)
    cmeta_field(double, score)
);

suite("Engine API") {
    group("CMeta Native Type System and NativeFactStore") {
        it("registers CMeta struct, inserts native facts zero-serialization, and matches rules") {
            char const* rfl = R"(
                rule "Find Qualifying Adults"
                when
                    $p : PersonNative(age >= 18 && score >= 80.0)
                then
                end
            )";

            ParsingResult result;
            auto kb = build_knowledge_base(
                rfl, result, "cmeta_test.rfl", true, {},
                {cmeta_reflected_data(PersonNative)});
            check(result.success);
            check(kb != nullptr);

            auto const* td = kb->type_catalog().find_by_name("PersonNative");
            check(td != nullptr);
            check(td->is_external_cmeta);
            check_equal(td->payload_size, sizeof(PersonNative));

            auto session = kb->create_session();
            check(session != nullptr);

            PersonNative john{30, 92.5};
            PersonNative amy{15, 99.0};
            PersonNative bob{25, 70.0};

            Fact* f_john = session->insert_cmeta(td->type_id, &john, sizeof(john));
            Fact* f_amy = session->insert_cmeta(td->type_id, &amy, sizeof(amy));
            Fact* f_bob = session->insert_cmeta(td->type_id, &bob, sizeof(bob));
            check(f_john != nullptr);
            check(f_amy != nullptr);
            check(f_bob != nullptr);
            check(f_john->is_native_backed());
            check(f_john->fields.empty()); // Zero InternedKeyMap construction on native hot path

            check_equal(session->get_fact_count(), 3u);
            check_equal(session->fire_all_rules(), 1);

            // Native in-place update triggers match on Bob
            PersonNative bob_updated{25, 88.0};
            session->update_cmeta(f_bob, &bob_updated, sizeof(bob_updated));
            check_equal(session->fire_all_rules(), 1);

            // Batch insert + retract reclaims NativeFactStore memory
            PersonNative batch[2] = {{40, 85.0}, {12, 95.0}};
            auto inserted = session->insert_cmeta_batch(td->type_id, batch, sizeof(PersonNative), 2);
            check_equal(inserted.size(), 2u);
            check_equal(session->fire_all_rules(), 1);

            size_t const mem_before = session->memory_used_bytes();
            session->retract_fact(inserted[0]);
            session->retract_fact(inserted[1]);
            check(session->memory_used_bytes() < mem_before);
        }

        it("fails fast on unknown type_id, payload size mismatch, and hard memory quota") {
            char const* rfl = R"(
                rule "Noop"
                when
                    PersonNative(age > 0)
                then
                end
            )";

            ParsingResult result;
            auto kb = build_knowledge_base(
                rfl, result, "cmeta_limits.rfl", true, {},
                {cmeta_reflected_data(PersonNative)});
            check(result.success);
            auto const* td = kb->type_catalog().find_by_name("PersonNative");
            check(td != nullptr);

            auto session = kb->create_session();
            PersonNative sample{20, 50.0};

            check_throws_as(session->insert_cmeta(9999, &sample, sizeof(sample)),
                            std::invalid_argument);
            check_throws_as(session->insert_cmeta(td->type_id, &sample, sizeof(sample) - 1),
                            std::invalid_argument);

            // Enforce hard NativeFactStore memory quota
            session->set_max_memory_bytes(1);
            check_throws_as(session->insert_cmeta(td->type_id, &sample, sizeof(sample)),
                            rulesforge::ResourceLimitException);
        }
    }
}
