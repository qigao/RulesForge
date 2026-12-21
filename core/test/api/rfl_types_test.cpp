#include "rfl_parser.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"
#include "test_helpers.hpp"
#include "tinytest.hpp"

#include <cmeta/data_reflect.h>

// Native POD C/C++ struct reflected via CMeta.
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
        it("owns synthesized string and byte buffers across insert, update and batch retraction") {
            ParsingResult result;
            auto kb = build_knowledge_base(R"(
                declare Packet label: String raw: bytes end
                rule "one" when Packet(label == "one") then end
            )", result);
            check_true(result.success);
            check_not_null(kb.get());
            auto const* td = kb->type_catalog().find_by_name("Packet");
            check_not_null(td);
            auto session = kb->create_session();
            struct Packet {
                rulesforge::NativeStringSlot label;
                rulesforge::NativeBytesSlot raw;
            };
            char label[] = "one";
            uint8_t bytes[] = {1, 0, 2};
            Packet packet{{label, 3}, {bytes, 3}};
            auto* fact = session->insert_cmeta(td->type_id, &packet, sizeof(packet));
            label[0] = 'd';
            bytes[2] = 4;
            auto stored_label = fact->get_field("label");
            auto stored_bytes = fact->get_field("raw");
            check_equal(std::get<std::string>(stored_label.value()), "one");
            check_equal(std::get<BytesValue>(stored_bytes.value()).bytes.at(2), 2);
            check_equal(session->fire_all_rules(), 1);
            auto invalid = packet;
            invalid.label.data = nullptr;
            check_throws_as(session->update_cmeta(fact, &invalid, sizeof(invalid)), std::invalid_argument);
            check_true(session->is_consistent());
            session->update_cmeta(fact, &packet, sizeof(packet));
            stored_label = fact->get_field("label");
            check_equal(std::get<std::string>(stored_label.value()), "dne");
            auto batch = session->insert_cmeta_batch(td->type_id, &packet, sizeof(packet), 1);
            label[0] = 'g';
            bytes[2] = 6;
            session->retract_fact(fact);
            stored_label = batch.front()->get_field("label");
            stored_bytes = batch.front()->get_field("raw");
            check_equal(std::get<std::string>(stored_label.value()), "dne");
            check_equal(std::get<BytesValue>(stored_bytes.value()).bytes.at(2), 4);
            session->retract_facts(batch);
            check_equal(session->get_fact_count(), 0u);
        }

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
