#include "tinytest.hpp"
#include "rules_forge.h"
#include "data_bind.h"
#include "data_bind_temporal_adapter.h"
#include "model/fact.hpp"

#include <cmeta/data_reflect.h>
#include <cmath>
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <cstring>

namespace {
void write_u32_le(uint8_t* buf, size_t offset, uint32_t value) {
    buf[offset + 0] = static_cast<uint8_t>(value & 0xffu);
    buf[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xffu);
    buf[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xffu);
    buf[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xffu);
}

std::filesystem::path write_temp_schema(std::string const& name, std::string const& schema_text) {
    auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream schema(path, std::ios::binary);
    schema << schema_text;
    return path;
}

bool read_sint_from_cmeta(cmeta_data_desc const* desc, void const* data, size_t size, int64_t& out) {
    if (!desc || !data) return false;
    if (desc->kind == CMETA_DATA_SINT) {
        if (size == 1) { int8_t v = 0; std::memcpy(&v, data, 1); out = v; return true; }
        if (size == 2) { int16_t v = 0; std::memcpy(&v, data, 2); out = v; return true; }
        if (size == 4) { int32_t v = 0; std::memcpy(&v, data, 4); out = v; return true; }
        if (size == 8) { int64_t v = 0; std::memcpy(&v, data, 8); out = v; return true; }
    } else if (desc->kind == CMETA_DATA_UINT && size <= 4) {
        uint64_t u = 0;
        if (size == 1) { uint8_t v = 0; std::memcpy(&v, data, 1); u = v; }
        else if (size == 2) { uint16_t v = 0; std::memcpy(&v, data, 2); u = v; }
        else if (size == 4) { uint32_t v = 0; std::memcpy(&v, data, 4); u = v; }
        out = static_cast<int64_t>(u);
        return true;
    }
    return false;
}

ruleforge_status_t read_field_sint(ruleforge_fact_t fact, char const* field, int64_t& out) {
    cmeta_data_desc const* desc = nullptr;
    void const* data = nullptr;
    size_t size = 0;
    auto st = ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size);
    if (st != RULES_FORGE_OK) return st;
    return read_sint_from_cmeta(desc, data, size, out)
        ? RULES_FORGE_OK : RULES_FORGE_ERROR_INVALID_ARGUMENT;
}

ruleforge_status_t read_field_uint64(ruleforge_fact_t fact, char const* field, uint64_t& out) {
    cmeta_data_desc const* desc = nullptr;
    void const* data = nullptr;
    size_t size = 0;
    auto st = ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size);
    if (st != RULES_FORGE_OK) return st;
    if (!desc || !data || desc->kind != CMETA_DATA_UINT) return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    if (size == 1) { uint8_t v = 0; std::memcpy(&v, data, 1); out = v; return RULES_FORGE_OK; }
    if (size == 2) { uint16_t v = 0; std::memcpy(&v, data, 2); out = v; return RULES_FORGE_OK; }
    if (size == 4) { uint32_t v = 0; std::memcpy(&v, data, 4); out = v; return RULES_FORGE_OK; }
    if (size == 8) { uint64_t v = 0; std::memcpy(&v, data, 8); out = v; return RULES_FORGE_OK; }
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
}

ruleforge_status_t read_field_double(ruleforge_fact_t fact, char const* field, double& out) {
    cmeta_data_desc const* desc = nullptr;
    void const* data = nullptr;
    size_t size = 0;
    auto st = ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size);
    if (st != RULES_FORGE_OK) return st;
    if (!desc || !data) return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    if (desc->kind == CMETA_DATA_FLOAT) {
        if (size == 4) { float v = 0; std::memcpy(&v, data, 4); out = v; return RULES_FORGE_OK; }
        if (size == 8) { double v = 0; std::memcpy(&v, data, 8); out = v; return RULES_FORGE_OK; }
    }
    int64_t iv = 0;
    if (read_sint_from_cmeta(desc, data, size, iv)) {
        out = static_cast<double>(iv);
        return RULES_FORGE_OK;
    }
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
}

ruleforge_status_t read_field_bool(ruleforge_fact_t fact, char const* field, bool& out) {
    cmeta_data_desc const* desc = nullptr;
    void const* data = nullptr;
    size_t size = 0;
    auto st = ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size);
    if (st != RULES_FORGE_OK) return st;
    if (!desc || !data || desc->kind != CMETA_DATA_BOOL || size != 1)
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    uint8_t b = 0;
    std::memcpy(&b, data, 1);
    out = (b != 0);
    return RULES_FORGE_OK;
}

ruleforge_status_t read_field_string(ruleforge_fact_t fact, char const* field, std::string& out) {
    cmeta_data_desc const* desc = nullptr;
    void const* data = nullptr;
    size_t size = 0;
    auto st = ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size);
    if (st != RULES_FORGE_OK) return st;
    if (!desc || !data || desc->kind != CMETA_DATA_STRING)
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    unsigned char const* bytes = nullptr;
    size_t len = 0;
    if (cmeta_data_buffer_read(desc, data, 1024 * 1024, &bytes, &len) != CMETA_OK)
        return RULES_FORGE_ERROR_GENERIC;
    out.assign(bytes ? reinterpret_cast<char const*>(bytes) : "", len);
    return RULES_FORGE_OK;
}

ruleforge_status_t read_field_bytes(ruleforge_fact_t fact, char const* field, std::vector<uint8_t>& out) {
    cmeta_data_desc const* desc = nullptr;
    void const* data = nullptr;
    size_t size = 0;
    auto st = ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size);
    if (st != RULES_FORGE_OK) return st;
    if (!desc || !data || desc->kind != CMETA_DATA_BYTES)
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    unsigned char const* bytes = nullptr;
    size_t len = 0;
    if (cmeta_data_buffer_read(desc, data, 1024 * 1024, &bytes, &len) != CMETA_OK)
        return RULES_FORGE_ERROR_GENERIC;
    out.assign(bytes, bytes + len);
    return RULES_FORGE_OK;
}

ruleforge_status_t read_field_enum(ruleforge_fact_t fact, char const* field,
                                   std::string& out_name, uint64_t& out_raw) {
    cmeta_data_desc const* desc = nullptr;
    void const* data = nullptr;
    size_t size = 0;
    auto st = ruleforge_fact_get_field_cmeta(fact, field, &desc, &data, &size);
    if (st != RULES_FORGE_OK) return st;
    if (!desc || !data || desc->kind != CMETA_DATA_ENUM)
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    uint64_t raw = 0;
    if (size == 1) { uint8_t v = 0; std::memcpy(&v, data, 1); raw = v; }
    else if (size == 2) { uint16_t v = 0; std::memcpy(&v, data, 2); raw = v; }
    else if (size == 4) { uint32_t v = 0; std::memcpy(&v, data, 4); raw = v; }
    else if (size == 8) { uint64_t v = 0; std::memcpy(&v, data, 8); raw = v; }
    else return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    out_raw = raw;
    out_name.clear();
    auto const* shape = static_cast<cmeta_data_enum_shape const*>(desc->shape);
    if (shape && shape->meta && shape->meta->items) {
        for (size_t i = 0; i < shape->meta->count; ++i) {
            if (static_cast<uint64_t>(shape->meta->items[i].value) == raw) {
                out_name = shape->meta->items[i].symbol ? shape->meta->items[i].symbol : "";
                break;
            }
        }
    }
    return RULES_FORGE_OK;
}

struct NativeOrder {
    int64_t id;
    double amount;
    int32_t priority;
    bool urgent;
};

cmeta_reflect_value(
    NativeOrder,
    "test.NativeOrder",
    cmeta_data_field(int64_t, id, &cmeta_data_int64, &cmeta_type_int64)
    cmeta_field(double, amount)
    cmeta_field(int32_t, priority)
    cmeta_field(bool, urgent)
);

int invoke_is_vip_order(void* user_data, void* out_result,
                        void const* const* args, size_t arg_count) {
    if (!out_result || !args || arg_count != 2 || !args[0] || !args[1]) return -1;
    double amount = *static_cast<double const*>(args[0]);
    int32_t priority = *static_cast<int32_t const*>(args[1]);
    double threshold = user_data ? *static_cast<double const*>(user_data) : 500.0;
    *static_cast<bool*>(out_result) = (amount >= threshold && priority >= 2);
    return 0;
}

cmeta_param_desc const kIsVipParams[] = {
    {sizeof(cmeta_param_desc), "amount", &cmeta_type_double, CMETA_PARAM_IN},
    {sizeof(cmeta_param_desc), "priority", &cmeta_type_int32, CMETA_PARAM_IN},
};

cmeta_function_desc const kIsVipFuncDesc = {
    sizeof(cmeta_function_desc),
    "is_vip_order",
    &cmeta_type_bool,
    kIsVipParams,
    2,
    CMETA_EFFECT_PURE,
    CMETA_PROP_DETERMINISTIC,
    CMETA_RESULT_VALUE,
};
}

suite("CAPI") {
    group("Initialization and Cleanup") {
        it("initializes and cleans up") {
            check_greater_equal(DATA_BIND_VERSION, 30000);
            check_equal(DATA_BIND_ABI_VERSION, 15);
            check_equal(data_bind_library_version(), DATA_BIND_VERSION);
            check_equal(data_bind_abi_version(), DATA_BIND_ABI_VERSION);
            check_not_null(data_bind_version_string());
            check_equal(ruleforge_init(), RULES_FORGE_OK);
            check_equal(ruleforge_cleanup(), RULES_FORGE_OK);
        }

        it("deep clones all DataBind value storage independently") {
            char const* schema =
                "composite Header { uint32 seq; uint64 ts; } "
                "message CloneFact { Header header; uuid id; datetime at; date d; "
                "time t; duration span; decimal price; bigint count; money total; "
                "list<uint32> values; set<string> tags; map<string,int32> attrs; bytes raw; }";
            char const* json =
                R"({"header":{"seq":7,"ts":99},"values":[3,4],)"
                R"("tags":["alpha","beta"],"attrs":{"x":30,"y":40},"raw":"Az",)"
                R"("id":"01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001",)"
                R"("at":"Sat, 04 Mar 2006 13:27:54 GMT","d":"2026-06-28",)"
                R"("t":"09:30:05.123","span":"1h30m5s250ms","price":"123.4500",)"
                R"("count":"000123456789012345678901234567890",)"
                R"("total":{"amount":"99.9900","currency":"EUR"}})";
            DataBind* codec = nullptr;
            DataBindValue* source = nullptr;
            DataBindValue* copy = nullptr;
            DataBindError error = DATA_BIND_ERROR_INIT;

            check_equal(data_bind_create_from_text(
                             schema, std::strlen(schema), &codec, &error), DATA_BIND_OK);
            check_not_null(codec);
            if (codec) {
                check_equal(data_bind_parse_json(
                                 codec, "CloneFact", json, std::strlen(json),
                                 &source, &error), DATA_BIND_OK);
                check_not_null(source);
            }
            if (source) {
                auto const* source_header = data_bind_value_get(source, "header");
                auto const* source_values = data_bind_value_get(source, "values");
                auto const* source_tags = data_bind_value_get(source, "tags");
                auto const* source_attrs = data_bind_value_get(source, "attrs");
                size_t source_bytes_len = 0;
                uint8_t const* source_bytes = nullptr;
                char const* source_bigint = nullptr;
                size_t source_bigint_len = 0;
                check_equal(data_bind_value_get_bytes(
                                data_bind_value_get(source, "raw"), &source_bytes, &source_bytes_len),
                            DATA_BIND_OK);
                check_equal(data_bind_value_get_bigint(
                                data_bind_value_get(source, "count"), &source_bigint, &source_bigint_len),
                            DATA_BIND_OK);

                check_equal(data_bind_value_clone(source, &copy), DATA_BIND_OK);
                check_not_null(copy);
                if (copy) {
                    check_not_equal(static_cast<void const*>(copy),
                                    static_cast<void const*>(source));
                    check_not_equal(
                        static_cast<void const*>(data_bind_value_get(copy, "header")),
                        static_cast<void const*>(source_header));
                    check_not_equal(
                        static_cast<void const*>(data_bind_value_get(copy, "values")),
                        static_cast<void const*>(source_values));
                    check_not_equal(
                        static_cast<void const*>(data_bind_value_get(copy, "tags")),
                        static_cast<void const*>(source_tags));
                    check_not_equal(
                        static_cast<void const*>(data_bind_value_get(copy, "attrs")),
                        static_cast<void const*>(source_attrs));
                    size_t copy_bytes_len = 0;
                    uint8_t const* copy_bytes = nullptr;
                    check_equal(data_bind_value_get_bytes(
                                    data_bind_value_get(copy, "raw"), &copy_bytes, &copy_bytes_len),
                                DATA_BIND_OK);
                    check_equal(copy_bytes_len, source_bytes_len);
                    check_not_equal(static_cast<void const*>(copy_bytes),
                                    static_cast<void const*>(source_bytes));
                    char const* copy_bigint = nullptr;
                    size_t copy_bigint_len = 0;
                    check_equal(data_bind_value_get_bigint(
                                    data_bind_value_get(copy, "count"), &copy_bigint, &copy_bigint_len),
                                DATA_BIND_OK);
                    check_equal(copy_bigint_len, source_bigint_len);
                    check_not_equal(static_cast<void const*>(copy_bigint),
                                    static_cast<void const*>(source_bigint));
                }
            }

            data_bind_value_free(source);
            source = nullptr;
            if (copy) {
                auto const* header = data_bind_value_get(copy, "header");
                int32_t sequence = 0;
                check_equal(data_bind_value_get_int32(data_bind_value_get(header, "seq"), &sequence),
                            DATA_BIND_OK);
                check_equal(sequence, 7);

                auto const* values = data_bind_value_get(copy, "values");
                check(data_bind_value_kind(values) == DATA_BIND_VALUE_LIST);
                check_equal(data_bind_value_count(values), 2);
                int32_t number = 0;
                check_equal(data_bind_value_get_int32(data_bind_value_at(values, 1), &number),
                            DATA_BIND_OK);
                check_equal(number, 4);

                auto const* tags = data_bind_value_get(copy, "tags");
                check(data_bind_value_kind(tags) == DATA_BIND_VALUE_SET);
                check_equal(data_bind_value_count(tags), 2);
                char const* tag = nullptr;
                size_t tag_len = 0;
                check_equal(data_bind_value_get_string(data_bind_value_at(tags, 1), &tag, &tag_len),
                            DATA_BIND_OK);
                if (tag) {
                    check_equal(std::string(tag, tag_len), std::string("beta"));
                }

                auto const* attrs = data_bind_value_get(copy, "attrs");
                check(data_bind_value_kind(attrs) == DATA_BIND_VALUE_MAP);
                check_equal(data_bind_value_count(attrs), 2);
                DataBindMapEntry first_attr = data_bind_value_map_entry_at(attrs, 0);
                check_equal(first_attr.key, "x");
                int32_t attribute = 0;
                check_equal(data_bind_value_get_int32(first_attr.value, &attribute), DATA_BIND_OK);
                check_equal(attribute, 30);

                size_t bytes_len = 0;
                uint8_t const* bytes = nullptr;
                check_equal(data_bind_value_get_bytes(data_bind_value_get(copy, "raw"), &bytes, &bytes_len),
                            DATA_BIND_OK);
                check_equal(bytes_len, 2);
                if (bytes_len == 2 && bytes) {
                    check_equal(std::memcmp(bytes, "Az", 2), 0);
                }

                char text[64] = {0};
                check_equal(data_bind_value_format_uuid(
                                 data_bind_value_get(copy, "id"), text, sizeof(text)),
                             "01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001");
                DataBindDateTime datetime{};
                check_equal(data_bind_value_get_datetime(data_bind_value_get(copy, "at"), &datetime),
                            DATA_BIND_OK);
                int64_t seconds = 0;
                check_equal(data_bind_temporal_to_unix_seconds(&datetime, &seconds), DATA_BIND_OK);
                check_equal(seconds, 1141478874);

                DataBindDate date{};
                check_equal(data_bind_value_get_date(
                                 data_bind_value_get(copy, "d"), &date), DATA_BIND_OK);
                check_equal(date.year, 2026);
                DataBindTime time{};
                check_equal(data_bind_value_get_time(
                                 data_bind_value_get(copy, "t"), &time), DATA_BIND_OK);
                check_equal(time.millisecond, 123);
                int64_t duration = 0;
                check_equal(data_bind_value_get_duration_milliseconds(
                                data_bind_value_get(copy, "span"), &duration), DATA_BIND_OK);
                check_equal(duration, 5405250);

                DataBindDecimal decimal{};
                check_equal(data_bind_value_get_decimal(
                                 data_bind_value_get(copy, "price"), &decimal), DATA_BIND_OK);
                check_equal(static_cast<int>(decimal.mantissa), 12345);
                check_equal(decimal.scale, 2);
                char const* bigint = nullptr;
                size_t bigint_len = 0;
                check_equal(data_bind_value_get_bigint(data_bind_value_get(copy, "count"),
                                                       &bigint, &bigint_len), DATA_BIND_OK);
                if (bigint) {
                    check_equal(std::string(bigint, bigint_len),
                                std::string("123456789012345678901234567890"));
                }
                DataBindMoney money{};
                check_equal(data_bind_value_get_money(
                                 data_bind_value_get(copy, "total"), &money), DATA_BIND_OK);
                check_equal(money.currency, "EUR");
                check_equal(static_cast<int>(money.amount.mantissa), 9999);
            }
            data_bind_value_free(copy);
            data_bind_free(codec);
        }
    }

    group("Version Information") {
        it("returns version string") {
            const char* version = ruleforge_get_version();
            check_not_null(version);
            check_equal(version, RULESFORGE_VERSION_STRING);
        }
    }

    group("Error Handling") {
        it("reports errors correctly") {
            ruleforge_init();
            ruleforge_status_t status = ruleforge_kb_create(nullptr);
            check_not_equal(status, RULES_FORGE_OK);
            check_contains(ruleforge_get_last_error_message(), "NULL");
            ruleforge_cleanup();
        }
    }

    group("Knowledge Base Management") {
        it("creates and destroys knowledge base") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;

            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            check_not_null(kb);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);

            ruleforge_cleanup();
        }

        it("matches and exposes exact imported enum members") {
            ruleforge_init();
            auto schema_path = write_temp_schema(
                "rulesforge_capi_kb_schema_registry.schema",
                "schema Registry [id(53), version(1), byte_order(little)]; "
                "enum Side <uint8> { Buy = 7; Sell = 42; } "
                "enum Code32 <uint32> { Max32 = 4294967295; } "
                "enum Code64 <uint64> { Max64 = 18446744073709551615; } "
                "message Order { "
                "[name(\"order-id\"), alias(\"legacy-id\")] uint32 id; "
                "Side side; Code32 code; Code64 serial; }");
            std::string rfl = std::string("import schema \"")
                + schema_path.generic_string()
                + "\"\nquery SellOrders() returns ($o: Order)\n$o : Order(side == Side.Sell && code == Code32.Max32 &&"
                  " serial == Code64.Max64)\nend\n"
                  "query BuyOrders() returns ($o: Order)\n$o : Order(side == Side.Buy)\nend\n";

            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            check_equal(ruleforge_kb_load_rfl(kb, rfl.c_str()), RULES_FORGE_OK);

            int exists = 0;
            check_equal(ruleforge_kb_has_schema_type(kb, "Order", &exists), RULES_FORGE_OK);
            check_equal(exists, 1);
            check_equal(ruleforge_kb_has_schema_type(kb, "Side", &exists), RULES_FORGE_OK);
            check_equal(exists, 1);
            check_equal(ruleforge_kb_has_schema_type(kb, "Missing", &exists), RULES_FORGE_OK);
            check_equal(exists, 0);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            ruleforge_fact_t* inserted_facts = nullptr;
            int inserted_count = 0;
            char const* order_json = R"({"legacy-id":7,"side":"Sell","code":4294967295,"serial":"Max64"})";
            check_equal(ruleforge_session_insert_encoded(
                             session, "Order", RULES_FORGE_FORMAT_JSON, order_json,
                             std::strlen(order_json), nullptr, 0, &inserted_facts, &inserted_count),
                         RULES_FORGE_OK);
            check_equal(inserted_count, 1);
            ruleforge_fact_t fact = inserted_facts ? inserted_facts[0] : nullptr;
            ruleforge_fact_array_free(inserted_facts);
            check_not_null(fact);

            int64_t order_id = 0;
            check_equal(read_field_sint(fact, "id", order_id), RULES_FORGE_OK);
            check_equal(order_id, 7);
            int64_t unused_int = 0;
            check_not_equal(read_field_sint(fact, "order-id", unused_int), RULES_FORGE_OK);
            check_not_equal(read_field_sint(fact, "legacy-id", unused_int), RULES_FORGE_OK);

            std::string enum_name;
            uint64_t enum_raw = 0;
            check_equal(read_field_enum(fact, "side", enum_name, enum_raw), RULES_FORGE_OK);
            check_equal(enum_name, std::string("Sell"));
            check_equal(enum_raw, uint64_t{42});

            check_equal(read_field_enum(fact, "code", enum_name, enum_raw), RULES_FORGE_OK);
            check_equal(enum_name, std::string("Max32"));
            check_equal(enum_raw, uint64_t{4294967295ULL});
            check_equal(read_field_enum(fact, "serial", enum_name, enum_raw), RULES_FORGE_OK);
            check_equal(enum_name, std::string("Max64"));
            check_equal(enum_raw, uint64_t{UINT64_MAX});

            for (auto const* name : {"SellOrders", "BuyOrders"}) {
                ruleforge_query_result_t orders = nullptr;
                check_equal(ruleforge_session_query(session, name, nullptr, 0, &orders), RULES_FORGE_OK);
                check_equal(ruleforge_query_result_get_size(orders),
                            std::string_view(name) == "SellOrders" ? 1 : 0);
                check_equal(ruleforge_query_result_destroy(orders), RULES_FORGE_OK);
            }

            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("matches imported enum collection entries after strict JSON ingestion") {
            check_equal(ruleforge_init(), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_enum_collections.schema",
                "schema Collections [id(54), version(1), byte_order(little)]; "
                "enum Side <uint8> { Buy = 7; Sell = 42; } "
                "enum Code <uint64> { Max64 = 18446744073709551615; } "
                "message Order { list<Side> history; set<Code> codes; map<string, Side> regions; }");
            std::string const rfl = std::string("import schema \"") + schema_path.generic_string()
                + "\"\nquery MatchingOrders() returns ($o: Order)\n"
                  "$o: Order(history[1] == Side.Sell && codes contains Code.Max64 && regions[\"west\"] == Side.Sell)\n"
                  "end\n";

            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto loaded = ruleforge_kb_load_rfl(kb, rfl.c_str());
            check(loaded == RULES_FORGE_OK, "%s", ruleforge_get_last_error_message());
            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);

            for (auto const* json : {
                     R"({"history":["Buy","Sell"],"codes":["Max64"],"regions":{"west":42}})",
                     R"({"history":[],"codes":[],"regions":{}})"}) {
                ruleforge_fact_t* facts = nullptr;
                int count = 0;
                auto inserted = ruleforge_session_insert_encoded(session, "Order", RULES_FORGE_FORMAT_JSON,
                                                                 json, std::strlen(json), nullptr, 0, &facts, &count);
                check(inserted == RULES_FORGE_OK, "%s", ruleforge_get_last_error_message());
                check_equal(count, 1);
                ruleforge_fact_array_free(facts);
            }

            ruleforge_query_result_t result = nullptr;
            check_equal(ruleforge_session_query(session, "MatchingOrders", nullptr, 0, &result), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_get_size(result), 1);
            check_equal(ruleforge_query_result_destroy(result), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            check_equal(ruleforge_cleanup(), RULES_FORGE_OK);
        }

        it("loads RFL") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            const char* simple_drl = R"(
declare Fact
    value: String
end

rule "HelloWorld"
    when
        $f : Fact(value == "hello")
    then
        // No action, just for parsing test
end
            )";
            check_equal(ruleforge_kb_load_rfl(kb, simple_drl), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            ruleforge_cleanup();
        }

        it("loads decision table CSV") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            const char* simple_csv = R"(
Rule Name,CONDITION value,ACTION result
Rule1,hello,world
Rule2,test,passed
)";
            check_equal(ruleforge_kb_load_decision_table_csv(kb, simple_csv), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            ruleforge_cleanup();
        }

        it("keeps previous knowledge base when a new load fails") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            const char* valid_drl = R"(
declare Fact
    id: long
end

rule "AnyFactRule"
    when
        $f : Fact()
    then
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, valid_drl), RULES_FORGE_OK);

            const char* invalid_drl = R"(
rule "Broken"
    when
        $f : MissingParen(
    then
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, invalid_drl), RULES_FORGE_ERROR_COMPILATION_FAILED);

            // Should still be able to create session from the previously loaded valid KB.
            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);

            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            ruleforge_cleanup();
        }
    }

    group("Stateful Session and Fact Management") {
        it("adds schema-bound JSON fact through Salts DataBind") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto schema_path = std::filesystem::temp_directory_path()
                / "rulesforge_capi_databind_json.schema";
            {
                std::ofstream schema(schema_path, std::ios::binary);
                schema << "schema Market [id(8), version(1), byte_order(little)]; "
                          "message Customer { int32 age; double score; string name; }";
            }

            std::string drl = std::string("import schema \"")
                + schema_path.generic_string()
                + R"("
                    query FindCustomer() returns ($c: Customer)
                        $c : Customer(age == 30 && name == "Alice")
                    end
                )";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            char const* customer_json = R"({"name":"Alice","age":30,"score":98.5})";
            ruleforge_fact_t* inserted_facts = nullptr;
            int inserted_count = 0;
            check_equal(
                ruleforge_session_insert_encoded(
                    session,
                    "Customer",
                    RULES_FORGE_FORMAT_JSON,
                    customer_json,
                    std::strlen(customer_json),
                    nullptr,
                    0,
                    &inserted_facts,
                    &inserted_count),
                RULES_FORGE_OK);
            check_equal(inserted_count, 1);
            ruleforge_fact_t fact = inserted_facts ? inserted_facts[0] : nullptr;
            ruleforge_fact_array_free(inserted_facts);
            check_not_null(fact);

            int64_t age = 0;
            check_equal(read_field_sint(fact, "age", age), RULES_FORGE_OK);
            check_equal((int)age, 30);

            double score = 0.0;
            check_equal(read_field_double(fact, "score", score), RULES_FORGE_OK);
            check(std::abs(score - 98.5) < 1e-12);

            ruleforge_query_result_t query_result = nullptr;
            check_equal(ruleforge_session_query(session, "FindCustomer", nullptr, 0, &query_result), RULES_FORGE_OK);
            check_not_null(query_result);
            check_equal(ruleforge_query_result_get_size(query_result), 1);

            check_equal(ruleforge_query_result_destroy(query_result), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("adds a schema-bound JSON fact from asynchronous chunks") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_databind_json_stream.schema",
                "schema Market [id(31), version(1), byte_order(little)]; "
                "message Customer { int32 age; double score; string name; }");
            std::string drl = std::string("import schema \"") + schema_path.generic_string() + R"("
query FindStreamCustomer() returns ($c: Customer)
    $c : Customer(age == 30 && name == "Alice")
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            ruleforge_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_data_bind_stream_create(
                             session, "Customer", RULES_FORGE_FORMAT_JSON, nullptr, 0, &stream),
                         RULES_FORGE_OK);
            check_not_null(stream);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_ERROR_INVALID_ARGUMENT);
            check_contains(ruleforge_get_last_error_message(), "active");

            char const* part_one = R"({"name":"Ali)";
            char const* part_two = R"(ce","age":30,"score":98.5})";
            check_equal(ruleforge_data_bind_stream_feed(stream, part_one, std::strlen(part_one)),
                         RULES_FORGE_OK);
            check_equal(ruleforge_data_bind_stream_feed(stream, part_two, std::strlen(part_two)),
                         RULES_FORGE_OK);
            check_equal(ruleforge_session_get_fact_count(session), 0);

            ruleforge_fact_t* facts = nullptr;
            int loaded = 0;
            check_equal(ruleforge_data_bind_stream_finish(stream, &facts, &loaded),
                         RULES_FORGE_OK);
            check_equal(loaded, 1);
            check_not_null(facts);
            check_equal(ruleforge_session_get_fact_count(session), 1);
            std::string name;
            check_equal(read_field_string(facts[0], "name", name), RULES_FORGE_OK);
            check_equal(name, std::string("Alice"));
            check_equal(ruleforge_data_bind_stream_feed(stream, " ", 1),
                         RULES_FORGE_ERROR_INVALID_ARGUMENT);

            ruleforge_fact_array_free(facts);
            check_equal(ruleforge_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("filters complete and streamed JSON by path before rule evaluation") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_databind_json_path.schema",
                "schema Market [id(34), version(1), byte_order(little)]; "
                "message Customer { int32 age; string name; }");
            std::string drl = std::string("import schema \"") + schema_path.generic_string() + R"("
query Adults() returns ($customer: Customer)
    $customer : Customer(age >= 18)
end
rule "Adult customer"
when
    Customer(age >= 18)
then
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            char const* json =
                R"({"customers":[{"name":"Alice","age":30},{"name":"Bob","age":17}],)"
                R"("ignored":[{"name":"Mallory","age":40}]})";
            char const* json_path = "$.customers[*]";

            ruleforge_stateful_session_t complete_session = nullptr;
            check_equal(ruleforge_session_create(kb, &complete_session), RULES_FORGE_OK);
            ruleforge_fact_t* complete_facts = nullptr;
            int complete_count = 0;
            check_equal(ruleforge_session_insert_encoded(
                             complete_session, "Customer", RULES_FORGE_FORMAT_JSON,
                             json, std::strlen(json), json_path, 1,
                             &complete_facts, &complete_count),
                         RULES_FORGE_OK);
            check_equal(complete_count, 2);
            check_equal(ruleforge_session_get_fact_count(complete_session), 2);
            int complete_fired = 0;
            check_equal(ruleforge_session_fire_all_rules(
                             complete_session, -1, &complete_fired), RULES_FORGE_OK);
            check_equal(complete_fired, 1);
            ruleforge_query_result_t complete_query = nullptr;
            check_equal(ruleforge_session_query(
                             complete_session, "Adults", nullptr, 0, &complete_query), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_get_size(complete_query), 1);

            ruleforge_stateful_session_t stream_session = nullptr;
            check_equal(ruleforge_session_create(kb, &stream_session), RULES_FORGE_OK);
            ruleforge_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_data_bind_stream_create(
                             stream_session, "Customer", RULES_FORGE_FORMAT_JSON,
                             json_path, 1, &stream), RULES_FORGE_OK);
            size_t split = std::strlen(json) / 2;
            check_equal(ruleforge_data_bind_stream_feed(stream, json, split), RULES_FORGE_OK);
            check_equal(ruleforge_data_bind_stream_feed(
                             stream, json + split, std::strlen(json) - split), RULES_FORGE_OK);
            ruleforge_fact_t* stream_facts = nullptr;
            int stream_count = 0;
            check_equal(ruleforge_data_bind_stream_finish(
                             stream, &stream_facts, &stream_count), RULES_FORGE_OK);
            check_equal(stream_count, complete_count);
            check_equal(ruleforge_session_get_fact_count(stream_session), 2);
            int stream_fired = 0;
            check_equal(ruleforge_session_fire_all_rules(
                             stream_session, -1, &stream_fired), RULES_FORGE_OK);
            check_equal(stream_fired, complete_fired);
            ruleforge_query_result_t stream_query = nullptr;
            check_equal(ruleforge_session_query(
                             stream_session, "Adults", nullptr, 0, &stream_query), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_get_size(stream_query), 1);

            ruleforge_stateful_session_t first_session = nullptr;
            check_equal(ruleforge_session_create(kb, &first_session), RULES_FORGE_OK);
            ruleforge_fact_t* first_facts = nullptr;
            int first_count = 0;
            check_equal(ruleforge_session_insert_encoded(
                             first_session, "Customer", RULES_FORGE_FORMAT_JSON,
                             json, std::strlen(json), json_path, 0,
                             &first_facts, &first_count), RULES_FORGE_OK);
            check_equal(first_count, 1);
            check_not_null(first_facts);
            std::string name;
            check_equal(read_field_string(first_facts[0], "name", name), RULES_FORGE_OK);
            check_equal(name, std::string("Alice"));
            ruleforge_fact_array_free(first_facts);

            check_equal(ruleforge_query_result_destroy(stream_query), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_destroy(complete_query), RULES_FORGE_OK);
            ruleforge_fact_array_free(stream_facts);
            ruleforge_fact_array_free(complete_facts);
            check_equal(ruleforge_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(first_session), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(stream_session), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(complete_session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("loads YAML roots and YPATH-selected facts through Salts DataBind") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_databind_yaml.schema",
                "schema Market [id(37), version(1), byte_order(little)]; "
                "message Customer { int32 age; string name; }");
            std::string drl = std::string("import schema \"") + schema_path.generic_string() + R"("
query Adults() returns ($customer: Customer)
    $customer : Customer(age >= 18)
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            char const* root_yaml = "name: Alice\nage: 30\n";
            ruleforge_stateful_session_t root_session = nullptr;
            check_equal(ruleforge_session_create(kb, &root_session), RULES_FORGE_OK);
            ruleforge_fact_t* root_facts = nullptr;
            int root_count = 0;
            check_equal(ruleforge_session_insert_encoded(
                             root_session, "Customer", RULES_FORGE_FORMAT_YAML,
                             root_yaml, std::strlen(root_yaml), nullptr, 0,
                             &root_facts, &root_count), RULES_FORGE_OK);
            check_equal(root_count, 1);
            check_not_null(root_facts);
            ruleforge_fact_array_free(root_facts);

            char const* yaml =
                "customers:\n"
                "  - name: Alice\n"
                "    age: 30\n"
                "  - name: Bob\n"
                "    age: 17\n"
                "ignored:\n"
                "  - name: Mallory\n"
                "    age: 40\n";
            char const* yaml_path = "/customers/*";

            ruleforge_stateful_session_t complete_session = nullptr;
            check_equal(ruleforge_session_create(kb, &complete_session), RULES_FORGE_OK);
            ruleforge_fact_t* complete_facts = nullptr;
            int complete_count = 0;
            check_equal(ruleforge_session_insert_encoded(
                             complete_session, "Customer", RULES_FORGE_FORMAT_YAML,
                             yaml, std::strlen(yaml), yaml_path, 1,
                             &complete_facts, &complete_count),
                         RULES_FORGE_OK);
            check_equal(complete_count, 2);

            ruleforge_stateful_session_t first_session = nullptr;
            check_equal(ruleforge_session_create(kb, &first_session), RULES_FORGE_OK);
            ruleforge_fact_t* first_facts = nullptr;
            int first_count = 0;
            check_equal(ruleforge_session_insert_encoded(
                             first_session, "Customer", RULES_FORGE_FORMAT_YAML,
                             yaml, std::strlen(yaml), yaml_path, 0,
                             &first_facts, &first_count), RULES_FORGE_OK);
            check_equal(first_count, 1);
            check_not_null(first_facts);
            std::string name;
            check_equal(read_field_string(first_facts[0], "name", name), RULES_FORGE_OK);
            check_equal(name, std::string("Alice"));
            ruleforge_fact_array_free(first_facts);

            ruleforge_stateful_session_t stream_session = nullptr;
            check_equal(ruleforge_session_create(kb, &stream_session), RULES_FORGE_OK);
            ruleforge_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_data_bind_stream_create(
                             stream_session, "Customer", RULES_FORGE_FORMAT_YAML,
                             yaml_path, 1, &stream), RULES_FORGE_OK);
            size_t split = std::strlen(yaml) / 2;
            check_equal(ruleforge_data_bind_stream_feed(stream, yaml, split), RULES_FORGE_OK);
            check_equal(ruleforge_data_bind_stream_feed(
                             stream, yaml + split, std::strlen(yaml) - split),
                         RULES_FORGE_OK);
            ruleforge_fact_t* stream_facts = nullptr;
            int stream_count = 0;
            check_equal(ruleforge_data_bind_stream_finish(
                             stream, &stream_facts, &stream_count), RULES_FORGE_OK);
            check_equal(stream_count, complete_count);
            check_equal(ruleforge_session_get_fact_count(stream_session), 2);

            ruleforge_fact_array_free(stream_facts);
            ruleforge_fact_array_free(complete_facts);
            check_equal(ruleforge_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(stream_session), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(first_session), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(complete_session), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(root_session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("adds schema-bound extended scalar facts through Salts DataBind") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto schema_path = std::filesystem::temp_directory_path()
                / "rulesforge_capi_databind_scalars.schema";
            {
                std::ofstream schema(schema_path, std::ios::binary);
                schema << "schema Market [id(12), version(1), byte_order(little)]; "
                          "message ScalarFact { "
                          "uuid id; uint64 counter; datetime observed_at; "
                          "date trade_date; time trade_time; duration latency; "
                          "decimal price; bigint sequence; money total; bool active; bytes raw; "
                          "}";
            }

            std::string drl = std::string("import schema \"")
                + schema_path.generic_string()
                + R"("
                    query FindScalar() returns ($s: ScalarFact)
                        $s : ScalarFact(
                            trade_date == "2026-06-28" &&
                            trade_time == "09:30:05.123" &&
                            observed_at == "2026-06-28T09:30:05.123Z" &&
                            latency == 5405250 &&
                            price == "123.45" &&
                            sequence == "123456789012345678901234567890" &&
                            total == "USD 123.45" &&
                            active == true
                        )
                    end

                    query StringUuidDoesNotMatch() returns ($s: ScalarFact)
                        $s : ScalarFact(
                            id == "01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001"
                        )
                    end
                )";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            char const* scalar_json = R"({
                        "id":"01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001",
                        "counter":18446744073709551615,
                        "raw":"Az",
                        "observed_at":"2026-06-28T09:30:05.123Z",
                        "trade_date":"2026-06-28",
                        "trade_time":"09:30:05.123",
                        "latency":"1h30m5s250ms",
                        "price":"123.4500",
                        "sequence":"000123456789012345678901234567890",
                        "total":{"amount":"123.4500","currency":"USD"},
                        "active":true
                    })";
            ruleforge_fact_t* facts = nullptr;
            int loaded = 0;
            check_equal(
                ruleforge_session_insert_encoded(
                    session,
                    "ScalarFact",
                    RULES_FORGE_FORMAT_JSON,
                    scalar_json,
                    std::strlen(scalar_json),
                    nullptr,
                    0,
                    &facts,
                    &loaded),
                RULES_FORGE_OK);
            check_equal(loaded, 1);
            check_not_null(facts);
            ruleforge_fact_t fact = facts[0];
            ruleforge_fact_array_free(facts);
            check_not_null(fact);

            cmeta_data_desc const* id_desc = nullptr;
            void const* id_data = nullptr;
            size_t id_size = 0;
            check_equal(ruleforge_fact_get_field_cmeta(fact, "id", &id_desc, &id_data, &id_size),
                        RULES_FORGE_OK);
            check_not_null(id_data);
            check_equal(id_size, sizeof(UuidValue));
            UuidValue actual_uuid{};
            std::memcpy(&actual_uuid, id_data, sizeof(UuidValue));
            UuidValue expected_uuid{};
            check_equal(
                uuid_parse_text("01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001", expected_uuid.data()),
                SALTS_OK);
            check(uuid_equal(actual_uuid.data(), expected_uuid.data()));

            auto check_cmeta_field_present = [&](char const* field_name) {
                cmeta_data_desc const* d = nullptr;
                void const* p = nullptr;
                size_t sz = 0;
                return ruleforge_fact_get_field_cmeta(fact, field_name, &d, &p, &sz) == RULES_FORGE_OK
                    && d != nullptr && p != nullptr && sz > 0;
            };
            check(check_cmeta_field_present("observed_at"));
            check(check_cmeta_field_present("trade_date"));
            check(check_cmeta_field_present("trade_time"));
            check(check_cmeta_field_present("latency"));
            check(check_cmeta_field_present("price"));
            check(check_cmeta_field_present("sequence"));
            check(check_cmeta_field_present("total"));

            std::string uuid_as_str;
            check_not_equal(read_field_string(fact, "id", uuid_as_str), RULES_FORGE_OK);

            cmeta_data_desc const* lat_desc = nullptr;
            void const* lat_data = nullptr;
            size_t lat_size = 0;
            check_equal(ruleforge_fact_get_field_cmeta(fact, "latency", &lat_desc, &lat_data, &lat_size),
                        RULES_FORGE_OK);
            check_not_null(lat_data);
            check_equal(lat_size, sizeof(DurationValue));
            DurationValue lat_val{};
            std::memcpy(&lat_val, lat_data, sizeof(DurationValue));
            check_equal((int)lat_val.milliseconds, 5405250);

            uint64_t counter_value = 0;
            check_equal(read_field_uint64(fact, "counter", counter_value), RULES_FORGE_OK);
            check(counter_value == UINT64_MAX);
            std::vector<uint8_t> raw_buffer;
            check_equal(read_field_bytes(fact, "raw", raw_buffer), RULES_FORGE_OK);
            check_equal(raw_buffer.size(), size_t{2});
            check(raw_buffer[0] == 'A' && raw_buffer[1] == 'z');

            bool active = false;
            check_equal(read_field_bool(fact, "active", active), RULES_FORGE_OK);
            check_true(active);
            int64_t active_as_int = 0;
            check_not_equal(read_field_sint(fact, "active", active_as_int), RULES_FORGE_OK);

            cmeta_data_desc const* total_desc = nullptr;
            void const* total_data = nullptr;
            size_t total_size = 0;
            check_equal(ruleforge_fact_get_field_cmeta(fact, "total", &total_desc, &total_data, &total_size),
                        RULES_FORGE_OK);
            check_not_null(total_desc);
            check_not_null(total_data);
            unsigned char const* money_bytes = nullptr;
            size_t money_len = 0;
            check_equal(cmeta_data_buffer_read(total_desc, total_data, 128, &money_bytes, &money_len),
                        CMETA_OK);
            check_equal(std::string(reinterpret_cast<char const*>(money_bytes), money_len),
                        std::string("USD 123.45"));

            ruleforge_query_result_t query_result = nullptr;
            check_equal(ruleforge_session_query(session, "FindScalar", nullptr, 0, &query_result), RULES_FORGE_OK);
            check_not_null(query_result);
            check_equal(ruleforge_query_result_get_size(query_result), 1);

            check_equal(ruleforge_query_result_destroy(query_result), RULES_FORGE_OK);
            query_result = nullptr;
            check_equal(
                ruleforge_session_query(session, "StringUuidDoesNotMatch", nullptr, 0, &query_result),
                RULES_FORGE_OK);
            check_not_null(query_result);
            check_equal(ruleforge_query_result_get_size(query_result), 0);

            check_equal(ruleforge_query_result_destroy(query_result), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("resolves short fact names against packaged declarations") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto schema_path = write_temp_schema(
                "rulesforge_capi_mqtt.schema",
                "schema Mqtt [id(20), version(1), byte_order(little)]; "
                "message MqttSubscribeTask { string client_id; string username; }");
            std::string packaged_drl = std::string(R"(
package mqtt.broker.rules

import schema ")") + schema_path.generic_string() + R"("

query FindSubscribeTask() returns ($task: MqttSubscribeTask)
    $task : MqttSubscribeTask(client_id == "rules-client")
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, packaged_drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            char const* task_json = R"({"client_id":"rules-client","username":"alice"})";
            check_equal(
                ruleforge_session_insert_encoded(
                    session,
                    "MqttSubscribeTask",
                    RULES_FORGE_FORMAT_JSON,
                    task_json,
                    std::strlen(task_json),
                    nullptr,
                    0,
                    nullptr,
                    nullptr),
                RULES_FORGE_OK);

            ruleforge_query_result_t query_result = nullptr;
            check_equal(ruleforge_session_query(session, "FindSubscribeTask", nullptr, 0, &query_result), RULES_FORGE_OK);
            check_not_null(query_result);
            check_equal(ruleforge_query_result_get_size(query_result), 1);

            ruleforge_fact_t fact = nullptr;
            check_equal(ruleforge_query_result_get_fact_at_index(query_result, 0, "task", &fact), RULES_FORGE_OK);
            check_not_null(fact);

            std::string username;
            check_equal(read_field_string(fact, "username", username), RULES_FORGE_OK);
            check_equal(username, std::string("alice"));

            check_equal(ruleforge_query_result_destroy(query_result), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("adds schema-bound binary fact through Salts DataBind") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto schema_path = std::filesystem::temp_directory_path()
                / "rulesforge_capi_databind_binary.schema";
            {
                std::ofstream schema(schema_path, std::ios::binary);
                schema << "schema Market [id(10), version(1), byte_order(little)]; "
                          "message BinaryFact { uint32 a; uint32 b; uint32 c; }";
            }

            std::string drl = std::string("import schema \"")
                + schema_path.generic_string()
                + R"("
                    query FindBinary() returns ($f: BinaryFact)
                        $f : BinaryFact(a == 100 && b == 200 && c == 300)
                    end
                )";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            uint8_t payload[12] = {0};
            write_u32_le(payload, 0, 100);
            write_u32_le(payload, 4, 200);
            write_u32_le(payload, 8, 300);

            ruleforge_fact_t* facts = nullptr;
            int loaded = 0;
            check_equal(
                ruleforge_session_insert_encoded(
                    session,
                    "BinaryFact",
                    RULES_FORGE_FORMAT_BINARY,
                    payload,
                    sizeof(payload),
                    nullptr,
                    0,
                    &facts,
                    &loaded),
                RULES_FORGE_OK);
            check_equal(loaded, 1);
            check_not_null(facts);
            ruleforge_fact_t fact = facts[0];
            ruleforge_fact_array_free(facts);
            check_not_null(fact);

            int64_t c = 0;
            check_equal(read_field_sint(fact, "c", c), RULES_FORGE_OK);
            check_equal((int)c, 300);

            ruleforge_query_result_t query_result = nullptr;
            check_equal(ruleforge_session_query(session, "FindBinary", nullptr, 0, &query_result), RULES_FORGE_OK);
            check_not_null(query_result);
            check_equal(ruleforge_query_result_get_size(query_result), 1);

            check_equal(ruleforge_query_result_destroy(query_result), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("adds schema-bound CSV facts through Salts DataBind") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto schema_path = std::filesystem::temp_directory_path()
                / "rulesforge_capi_databind_csv.schema";
            {
                std::ofstream schema(schema_path, std::ios::binary);
                schema << "schema Market [id(9), version(1), byte_order(little)]; "
                          "message Customer { int32 age; double score; string name; }";
            }

            std::string drl = std::string("import schema \"")
                + schema_path.generic_string()
                + R"("
                    rule "AnyCustomer"
                    when
                        $c : Customer(age >= 18)
                    then
                    end
                )";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            char const* csv = "name,age,score\nAlice,30,98.5\nBob,17,70.0\n";
            ruleforge_fact_t* facts = nullptr;
            int loaded = 0;
            check_equal(
                ruleforge_session_insert_encoded(
                    session,
                    "Customer",
                    RULES_FORGE_FORMAT_CSV,
                    csv,
                    std::strlen(csv),
                    nullptr,
                    1,
                    &facts,
                    &loaded),
                RULES_FORGE_OK);
            check_equal(loaded, 2);
            check_not_null(facts);
            check_equal(ruleforge_session_get_fact_count(session), 2);

            std::string name_buffer;
            check_equal(read_field_string(facts[0], "name", name_buffer), RULES_FORGE_OK);
            check_equal(name_buffer, std::string("Alice"));

            ruleforge_fact_array_free(facts);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("adds schema-bound CSV facts from asynchronous chunks") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_databind_csv_stream.schema",
                "schema Market [id(32), version(1), byte_order(little)]; "
                "message Customer { int32 age; double score; string name; }");
            std::string drl = std::string("import schema \"") + schema_path.generic_string() + R"("
rule "AnyCustomer"
when
    $c : Customer()
then
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            ruleforge_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_data_bind_stream_create(
                             session, "Customer", RULES_FORGE_FORMAT_CSV,
                             nullptr, 1, &stream),
                         RULES_FORGE_OK);
            char const* head = "name,age,score\nAli";
            char const* tail = "ce,30,98.5\nBob,17,70.0\n";
            check_equal(ruleforge_data_bind_stream_feed(stream, head, std::strlen(head)),
                         RULES_FORGE_OK);
            check_equal(ruleforge_data_bind_stream_feed(stream, tail, std::strlen(tail)),
                         RULES_FORGE_OK);

            ruleforge_fact_t* facts = nullptr;
            int loaded = 0;
            check_equal(ruleforge_data_bind_stream_finish(stream, &facts, &loaded),
                         RULES_FORGE_OK);
            check_equal(loaded, 2);
            check_not_null(facts);
            check_equal(ruleforge_session_get_fact_count(session), 2);

            ruleforge_fact_array_free(facts);
            check_equal(ruleforge_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("filters complete and streamed CSV by path before rule evaluation") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_databind_csv_path.schema",
                "schema Market [id(35), version(1), byte_order(little)]; "
                "message Customer { int32 age; string name; string region; }");
            std::string drl = std::string("import schema \"") + schema_path.generic_string() + R"("
rule "Adult customer"
when
    Customer(age >= 18)
then
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            char const* csv =
                "name_s,age_n,region_s\nAlice,30,west\nBob,17,west\nMallory,40,east\n";
            char const* csv_path = "region == \"west\"";

            ruleforge_stateful_session_t complete_session = nullptr;
            check_equal(ruleforge_session_create(kb, &complete_session), RULES_FORGE_OK);
            ruleforge_fact_t* complete_facts = nullptr;
            int complete_count = 0;
            check_equal(ruleforge_session_insert_encoded(
                             complete_session, "Customer", RULES_FORGE_FORMAT_CSV,
                             csv, std::strlen(csv), csv_path, 1,
                             &complete_facts, &complete_count),
                         RULES_FORGE_OK);
            check_equal(complete_count, 2);
            check_equal(ruleforge_session_get_fact_count(complete_session), 2);
            int complete_fired = 0;
            check_equal(ruleforge_session_fire_all_rules(
                             complete_session, -1, &complete_fired), RULES_FORGE_OK);
            check_equal(complete_fired, 1);

            ruleforge_stateful_session_t stream_session = nullptr;
            check_equal(ruleforge_session_create(kb, &stream_session), RULES_FORGE_OK);
            ruleforge_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_data_bind_stream_create(
                             stream_session, "Customer", RULES_FORGE_FORMAT_CSV,
                             csv_path, 1, &stream), RULES_FORGE_OK);
            size_t split = std::strlen(csv) / 2;
            check_equal(ruleforge_data_bind_stream_feed(stream, csv, split), RULES_FORGE_OK);
            check_equal(ruleforge_data_bind_stream_feed(
                             stream, csv + split, std::strlen(csv) - split), RULES_FORGE_OK);
            ruleforge_fact_t* stream_facts = nullptr;
            int stream_count = 0;
            check_equal(ruleforge_data_bind_stream_finish(
                             stream, &stream_facts, &stream_count), RULES_FORGE_OK);
            check_equal(stream_count, complete_count);
            check_equal(ruleforge_session_get_fact_count(stream_session), 2);
            int stream_fired = 0;
            check_equal(ruleforge_session_fire_all_rules(
                             stream_session, -1, &stream_fired), RULES_FORGE_OK);
            check_equal(stream_fired, complete_fired);

            ruleforge_fact_array_free(stream_facts);
            ruleforge_fact_array_free(complete_facts);
            check_equal(ruleforge_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(stream_session), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(complete_session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("rejects finishing an invalid DataBind stream without inserting facts") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_databind_invalid_stream.schema",
                "schema Market [id(33), version(1), byte_order(little)]; "
                "message Customer { int32 age; string name; }");
            std::string drl = std::string("import schema \"") + schema_path.generic_string() + R"("
rule "AnyCustomer"
when
    $c : Customer()
then
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            ruleforge_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_data_bind_stream_create(
                             session, "Customer", RULES_FORGE_FORMAT_JSON, nullptr, 0, &stream),
                         RULES_FORGE_OK);
            char const* invalid = R"({"name":"Alice","age":})";
            ruleforge_status_t feed_status =
                ruleforge_data_bind_stream_feed(stream, invalid, std::strlen(invalid));
            if (feed_status == RULES_FORGE_OK) {
                check_equal(ruleforge_data_bind_stream_finish(stream, nullptr, nullptr),
                             RULES_FORGE_ERROR_INVALID_ARGUMENT);
            } else {
                check_equal(feed_status, RULES_FORGE_ERROR_INVALID_ARGUMENT);
                check_equal(ruleforge_data_bind_stream_finish(stream, nullptr, nullptr),
                             RULES_FORGE_ERROR_INVALID_ARGUMENT);
            }
            check_equal(ruleforge_session_get_fact_count(session), 0);

            check_equal(ruleforge_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("adds schema-bound XML facts through Salts DataBind") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto schema_path = std::filesystem::temp_directory_path()
                / "rulesforge_capi_databind_xml.schema";
            {
                std::ofstream schema(schema_path, std::ios::binary);
                schema << "schema Market [id(11), version(1), byte_order(little)]; "
                          "enum Side <uint8> { Buy = 1; Sell = 2; } "
                          "message Order { uint32 id; Side side; string symbol; }";
            }

            std::string drl = std::string("import schema \"")
                + schema_path.generic_string()
                + R"("
                    query FindOrder() returns ($o: Order)
                        $o : Order(id == 2 && side == Side.Sell && symbol == "WXYZ")
                    end
                )";
            check_equal(ruleforge_kb_load_rfl(kb, drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            char const* xml =
                "<orders>"
                "<order><id>1</id><side>Buy</side><symbol>ABCD</symbol></order>"
                "<order><id>2</id><side>Sell</side><symbol>WXYZ</symbol></order>"
                "</orders>";
            ruleforge_fact_t* facts = nullptr;
            int loaded = 0;
            check_equal(
                ruleforge_session_insert_encoded(
                    session,
                    "Order",
                    RULES_FORGE_FORMAT_XML,
                    xml,
                    std::strlen(xml),
                    "//order",
                    1,
                    &facts,
                    &loaded),
                RULES_FORGE_OK);
            check_equal(loaded, 2);
            check_not_null(facts);

            uint64_t side = 0;
            std::string side_name;
            check_equal(read_field_enum(facts[1], "side", side_name, side), RULES_FORGE_OK);
            check_equal((int)side, 2);
            check_equal(side_name, std::string("Sell"));

            ruleforge_query_result_t query_result = nullptr;
            check_equal(ruleforge_session_query(session, "FindOrder", nullptr, 0, &query_result), RULES_FORGE_OK);
            check_not_null(query_result);
            check_equal(ruleforge_query_result_get_size(query_result), 1);

            ruleforge_stateful_session_t stream_session = nullptr;
            check_equal(ruleforge_session_create(kb, &stream_session), RULES_FORGE_OK);
            ruleforge_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_data_bind_stream_create(
                             stream_session, "Order", RULES_FORGE_FORMAT_XML,
                             "//order", 1, &stream), RULES_FORGE_OK);
            size_t split = std::strlen(xml) / 2;
            check_equal(ruleforge_data_bind_stream_feed(stream, xml, split), RULES_FORGE_OK);
            check_equal(ruleforge_data_bind_stream_feed(
                             stream, xml + split, std::strlen(xml) - split), RULES_FORGE_OK);
            ruleforge_fact_t* stream_facts = nullptr;
            int stream_loaded = 0;
            check_equal(ruleforge_data_bind_stream_finish(
                             stream, &stream_facts, &stream_loaded), RULES_FORGE_OK);
            check_equal(stream_loaded, loaded);
            ruleforge_query_result_t stream_query = nullptr;
            check_equal(ruleforge_session_query(
                             stream_session, "FindOrder", nullptr, 0, &stream_query), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_get_size(stream_query), 1);

            check_equal(ruleforge_query_result_destroy(stream_query), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_destroy(query_result), RULES_FORGE_OK);
            ruleforge_fact_array_free(stream_facts);
            ruleforge_fact_array_free(facts);
            check_equal(ruleforge_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(stream_session), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("fires all rules") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto schema_path = write_temp_schema(
                "rulesforge_capi_fire_fact.schema",
                "schema FireFact [id(21), version(1), byte_order(little)]; "
                "message Fact { int64 id; }");
            std::string simple_drl = std::string(R"(
import schema ")") + schema_path.generic_string() + R"("

rule "AnyFactRule"
    when
        $f : Fact()
    then
        // No action, just for firing test
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, simple_drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            const char* fact_type = "Fact";
            const char* fact_json = R"({"id": 1})";
            check_equal(ruleforge_session_insert_encoded(
                             session, fact_type, RULES_FORGE_FORMAT_JSON,
                             fact_json, std::strlen(fact_json), nullptr, 0,
                             nullptr, nullptr),
                         RULES_FORGE_OK);

            int fired_count = 0;
            check_equal(ruleforge_session_fire_all_rules(session, -1, &fired_count), RULES_FORGE_OK);
            check_equal(fired_count, 1);

            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("queries facts and accesses fields") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto schema_path = write_temp_schema(
                "rulesforge_capi_query_person.schema",
                "schema QueryPerson [id(23), version(1), byte_order(little)]; "
                "message Person { int32 age; string name; }");
            std::string query_drl = std::string(R"(
import schema ")") + schema_path.generic_string() + R"("

rule "PersonRule"
    when
        $p : Person(age > 18)
    then
        // No action
end

query AdultPersons() returns ($p: Person)
    $p : Person(age > 18)
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, query_drl.c_str()), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            char const* bob_json = R"({"name": "Bob", "age": 25})";
            char const* charlie_json = R"({"name": "Charlie", "age": 17})";
            char const* diana_json = R"({"name": "Diana", "age": 30})";
            check_equal(ruleforge_session_insert_encoded(
                             session, "Person", RULES_FORGE_FORMAT_JSON,
                             bob_json, std::strlen(bob_json), nullptr, 0, nullptr, nullptr),
                         RULES_FORGE_OK);
            check_equal(ruleforge_session_insert_encoded(
                             session, "Person", RULES_FORGE_FORMAT_JSON,
                             charlie_json, std::strlen(charlie_json), nullptr, 0, nullptr, nullptr),
                         RULES_FORGE_OK);
            check_equal(ruleforge_session_insert_encoded(
                             session, "Person", RULES_FORGE_FORMAT_JSON,
                             diana_json, std::strlen(diana_json), nullptr, 0, nullptr, nullptr),
                         RULES_FORGE_OK);

            check_equal(ruleforge_session_get_fact_count(session), 3);

            check_equal(ruleforge_session_fire_all_rules(session, -1, nullptr), RULES_FORGE_OK);

            ruleforge_query_result_t query_result = nullptr;
            check_equal(ruleforge_session_query(session, "AdultPersons", nullptr, 0, &query_result), RULES_FORGE_OK);
            check_not_null(query_result);

            int result_size = ruleforge_query_result_get_size(query_result);
            check_equal(result_size, 2);

            bool has_bob = false;
            bool has_diana = false;
            for (int i = 0; i < result_size; ++i) {
                ruleforge_fact_t fact_row = nullptr;
                check_equal(ruleforge_query_result_get_fact_at_index(query_result, i, "p", &fact_row), RULES_FORGE_OK);
                check_not_null(fact_row);

                std::string name_str;
                check_equal(read_field_string(fact_row, "name", name_str), RULES_FORGE_OK);

                double age_double = 0.0;
                check_equal(read_field_double(fact_row, "age", age_double), RULES_FORGE_OK);
                int64_t age_int = 0;
                check_equal(read_field_sint(fact_row, "age", age_int), RULES_FORGE_OK);

                if (name_str == "Bob") {
                    has_bob = true;
                    check_within(age_double, 25.0, 0.001);
                    check_equal(age_int, 25);
                } else if (name_str == "Diana") {
                    has_diana = true;
                    check_within(age_double, 30.0, 0.001);
                    check_equal(age_int, 30);
                }
            }
            check(has_bob);
            check(has_diana);

            // Keep field-missing path covered.
            ruleforge_fact_t any_fact = nullptr;
            check_equal(ruleforge_query_result_get_fact_at_index(query_result, 0, "p", &any_fact), RULES_FORGE_OK);
            std::string missing_val;
            check_not_equal(read_field_string(any_fact, "nonExistent", missing_val), RULES_FORGE_OK);

            check_equal(ruleforge_query_result_destroy(query_result), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("queries typed DataBind arguments and reads ordered scalar values through the C ABI") {
            check_equal(ruleforge_init(), RULES_FORGE_OK);
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            char const rfl[] = R"(
                query Echo($n: long, $tags: List<String>) returns ($tags: List<String>, $n: long)
                end
                query Integers($items: List<int>) returns ($items: List<int>)
                end
            )";
            check_equal(ruleforge_kb_load_rfl(kb, rfl), RULES_FORGE_OK);
            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            char const schema[] = "message Params { int64 n; list<string> tags; }";
            char const json[] = R"({"n":9007199254740993,"tags":["one","two"]})";
            DataBindError error = DATA_BIND_ERROR_INIT;
            DataBind* codec = nullptr;
            DataBindValue* input = nullptr;
            check_equal(data_bind_create_from_text(schema, sizeof(schema) - 1, &codec, &error), DATA_BIND_OK);
            check_equal(data_bind_parse_json(codec, "Params", json, sizeof(json) - 1, &input, &error), DATA_BIND_OK);
            ruleforge_query_argument_t arguments[] = {
                {nullptr, data_bind_value_get(input, "n"), nullptr},
                {nullptr, data_bind_value_get(input, "tags"), nullptr}
            };
            ruleforge_query_result_t result = nullptr;
            check_equal(ruleforge_session_query(session, "Integers", arguments + 1, 1, &result),
                        RULES_FORGE_ERROR_QUERY_FAILED);
            check(result == nullptr);
            check_equal(ruleforge_session_query(session, "Echo", arguments, 2, &result), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_get_size(result), 1);
            check_equal(ruleforge_query_result_get_column_count(result), 2);
            check_equal(std::string(ruleforge_query_result_get_column_name(result, 0)), std::string("$tags"));
            data_bind_value_free(input);
            data_bind_free(codec);

            ruleforge_query_cell_t tags{}, number{}, element{};
            cmeta_data_desc const* desc = nullptr;
            void const* data = nullptr;
            size_t data_size = 0;
            size_t count = 0;
            ruleforge_query_value_t key = nullptr;
            check_equal(ruleforge_query_result_get_cell(result, 0, 0, &tags), RULES_FORGE_OK);
            check_equal(ruleforge_query_value_get_cmeta(tags.value, &desc, &data, &data_size), RULES_FORGE_OK);
            check_not_null(desc);
            check_equal(desc->kind, CMETA_DATA_SEQUENCE);
            check_equal(ruleforge_query_value_get_count(tags.value, &count), RULES_FORGE_OK);
            check_equal(count, size_t{2});
            check_equal(ruleforge_query_value_get_element(tags.value, 1, &key, &element), RULES_FORGE_OK);
            check_equal(ruleforge_query_value_get_cmeta(element.value, &desc, &data, &data_size), RULES_FORGE_OK);
            check_not_null(desc);
            check_equal(desc->kind, CMETA_DATA_STRING);
            unsigned char const* elem_bytes = nullptr;
            size_t elem_len = 0;
            check_equal(cmeta_data_buffer_read(desc, data, 64, &elem_bytes, &elem_len), CMETA_OK);
            check_equal(std::string(reinterpret_cast<char const*>(elem_bytes), elem_len), std::string("two"));

            check_equal(ruleforge_query_result_get_cell(result, 0, 1, &number), RULES_FORGE_OK);
            check_equal(ruleforge_query_value_get_cmeta(number.value, &desc, &data, &data_size), RULES_FORGE_OK);
            check_not_null(desc);
            check_equal(desc->kind, CMETA_DATA_SINT);
            int64_t num_val = 0;
            std::memcpy(&num_val, data, sizeof(int64_t));
            check_equal(num_val, int64_t{9007199254740993});
            ruleforge_query_argument_t reused[] = {{nullptr, nullptr, number.value}, {nullptr, nullptr, tags.value}};
            ruleforge_query_result_t again = nullptr;
            check_equal(ruleforge_session_query(session, "Echo", reused, 2, &again), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_destroy(again), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_destroy(result), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            check_equal(ruleforge_cleanup(), RULES_FORGE_OK);
        }

        it("returns query error when query does not exist") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            const char* drl = R"(
declare Person
    name: String
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, drl), RULES_FORGE_OK);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            ruleforge_query_result_t query_result = reinterpret_cast<ruleforge_query_result_t>(0x1);
            check_equal(
                ruleforge_session_query(session, "NoSuchQuery", nullptr, 0, &query_result),
                RULES_FORGE_ERROR_QUERY_FAILED);
            check(query_result == nullptr);
            check_contains(ruleforge_get_last_error_message(), "not found");

            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            ruleforge_cleanup();

            // Keep this as the last test and extend it with consistency error mapping checks
            // so tinytest's current test-count cap still covers these assertions.
            ruleforge_init();
            kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            auto person_schema_path = write_temp_schema(
                "rulesforge_capi_propagation_person.schema",
                "schema PropagationPerson [id(24), version(1), byte_order(little)]; "
                "message Person { int32 age; string name; }");
            std::string failing_drl = std::string(R"(
import schema ")") + person_schema_path.generic_string() + R"("

rule "PropagationFailure"
    when
        $p : Person()
        eval(100 / $p.age > 1)
    then
        halt
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, failing_drl.c_str()), RULES_FORGE_OK);

            session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_not_null(session);

            char const* alice_json = R"({"name":"Alice","age":0})";
            auto propagation = ruleforge_session_insert_encoded(
                session, "Person", RULES_FORGE_FORMAT_JSON,
                alice_json, std::strlen(alice_json), nullptr, 0, nullptr, nullptr);
            if (propagation == RULES_FORGE_OK) {
                propagation = ruleforge_session_fire_all_rules(session, -1, nullptr);
            }
            check_not_equal(propagation, RULES_FORGE_OK);

            char const* bob_json = R"({"name":"Bob","age":40})";
            check_equal(
                ruleforge_session_insert_encoded(
                    session, "Person", RULES_FORGE_FORMAT_JSON,
                    bob_json, std::strlen(bob_json), nullptr, 0, nullptr, nullptr),
                RULES_FORGE_ERROR_SESSION_INCONSISTENT);
            check_contains(ruleforge_get_last_error_message(), "inconsistent");

            check_equal(
                ruleforge_session_enable_tracing(session, 1),
                RULES_FORGE_ERROR_SESSION_INCONSISTENT);
            check_equal(
                ruleforge_session_fire_all_rules(session, -1, nullptr),
                RULES_FORGE_ERROR_SESSION_INCONSISTENT);

            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(person_schema_path);
            ruleforge_cleanup();
        }
    }

    group("Continuous Session and DataBind") {
        it("pushes a schema-bound JSON event and exposes immutable outputs") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_continuous.schema",
                "schema Continuous [id(41), version(1), byte_order(little)]; "
                "message Event { int32 value; }");
            std::string rfl = std::string("import schema \"") + schema_path.generic_string() + R"("
declare Alert value: int end
rule "Emit Alert"
when
    Event() from entry-point "events"
then
    insert Alert { value = 7 }
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, rfl.c_str()), RULES_FORGE_OK);

            ruleforge_continuous_config_t config{};
            check_equal(ruleforge_continuous_config_init(&config), RULES_FORGE_OK);
            char const* output_types[] = {"Alert"};
            config.output_fact_types = output_types;
            config.output_fact_type_count = 1;
            config.event_retention_ms = 100;
            config.dedup_retention_ms = 200;

            ruleforge_continuous_session_t session = nullptr;
            check_equal(ruleforge_continuous_session_create(kb, &config, &session),
                         RULES_FORGE_OK);
            check_not_null(session);

            ruleforge_continuous_result_t result = nullptr;
            char const* event1_json = R"({"value":7})";
            check_equal(ruleforge_continuous_push_encoded(
                             session, "Event", RULES_FORGE_FORMAT_JSON,
                             event1_json, std::strlen(event1_json), "event-1",
                             "events", 100, &result),
                         RULES_FORGE_OK);
            check_not_null(result);
            check_equal(ruleforge_continuous_result_get_status(result),
                         RULES_FORGE_CONTINUOUS_COMMITTED);
            check_equal(ruleforge_continuous_result_get_rules_fired(result), 1);
            check_equal(ruleforge_continuous_result_get_output_count(result), 1);
            ruleforge_fact_t output = nullptr;
            check_equal(ruleforge_continuous_result_get_output(result, 0, &output),
                         RULES_FORGE_OK);
            int64_t value = 0;
            check_equal(read_field_sint(output, "value", value), RULES_FORGE_OK);
            check_equal(static_cast<int>(value), 7);
            uint64_t batch_id = ruleforge_continuous_result_get_batch_id(result);
            check_equal(ruleforge_continuous_acknowledge(session, batch_id), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_result_destroy(result), RULES_FORGE_OK);

            result = nullptr;
            char const* event2_yaml = "value: 8\n";
            check_equal(ruleforge_continuous_push_encoded(
                             session, "Event", RULES_FORGE_FORMAT_YAML,
                             event2_yaml, std::strlen(event2_yaml), "event-2",
                             "events", 101, &result),
                         RULES_FORGE_OK);
            check_equal(ruleforge_continuous_result_get_rules_fired(result), 1);
            check_equal(ruleforge_continuous_acknowledge(
                             session, ruleforge_continuous_result_get_batch_id(result)),
                         RULES_FORGE_OK);
            check_equal(ruleforge_continuous_result_destroy(result), RULES_FORGE_OK);

            result = nullptr;
            check_equal(ruleforge_continuous_advance_watermark(session, 202, &result),
                         RULES_FORGE_OK);
            int64_t watermark = 0;
            int has_watermark = 0;
            check_equal(ruleforge_continuous_result_get_watermark(
                             result, &watermark, &has_watermark), RULES_FORGE_OK);
            check_equal(has_watermark, 1);
            check_equal(static_cast<int>(watermark), 202);
            check_equal(ruleforge_continuous_acknowledge(
                             session, ruleforge_continuous_result_get_batch_id(result)),
                         RULES_FORGE_OK);
            check_equal(ruleforge_continuous_result_destroy(result), RULES_FORGE_OK);

            ruleforge_continuous_metrics_t metrics{};
            check_equal(ruleforge_continuous_get_metrics(session, &metrics), RULES_FORGE_OK);
            check_equal(metrics.accepted_events, 2);
            check_equal(metrics.active_events, 0);

            check_equal(ruleforge_continuous_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("commits an asynchronous DataBind event only when the stream finishes") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_continuous_stream.schema",
                "schema ContinuousStream [id(42), version(1), byte_order(little)]; "
                "message Event { int32 value; }");
            std::string rfl = std::string("import schema \"") + schema_path.generic_string() + R"("
rule "Observe"
when
    Event() from entry-point "events"
then
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, rfl.c_str()), RULES_FORGE_OK);
            ruleforge_continuous_config_t config{};
            check_equal(ruleforge_continuous_config_init(&config), RULES_FORGE_OK);
            ruleforge_continuous_session_t session = nullptr;
            check_equal(ruleforge_continuous_session_create(kb, &config, &session),
                         RULES_FORGE_OK);

            ruleforge_continuous_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_continuous_stream_create(
                             session, "Event", RULES_FORGE_FORMAT_JSON, "stream-1",
                             "events", 300, &stream), RULES_FORGE_OK);
            check_not_null(stream);
            check_equal(ruleforge_continuous_session_destroy(session),
                         RULES_FORGE_ERROR_INVALID_ARGUMENT);

            char const* first = R"({"val)";
            char const* second = R"(ue":9})";
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, first, std::strlen(first)), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, second, std::strlen(second)), RULES_FORGE_OK);
            ruleforge_continuous_metrics_t metrics{};
            check_equal(ruleforge_continuous_get_metrics(session, &metrics), RULES_FORGE_OK);
            check_equal(metrics.accepted_events, 0);

            ruleforge_continuous_result_t result = nullptr;
            check_equal(ruleforge_continuous_data_bind_stream_finish(stream, &result),
                         RULES_FORGE_OK);
            check_not_null(result);
            check_equal(ruleforge_continuous_result_get_rules_fired(result), 1);
            ruleforge_continuous_result_t duplicate_result = result;
            check_equal(ruleforge_continuous_data_bind_stream_finish(stream, &duplicate_result),
                         RULES_FORGE_ERROR_INVALID_ARGUMENT);
            check_null(duplicate_result);
            check_equal(ruleforge_continuous_get_metrics(session, &metrics), RULES_FORGE_OK);
            check_equal(metrics.accepted_events, 1);

            check_equal(ruleforge_continuous_result_destroy(result), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }

        it("commits path-selected JSON YAML CSV and XML batches from documents and streams") {
            ruleforge_init();
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            auto schema_path = write_temp_schema(
                "rulesforge_capi_continuous_path_batch.schema",
                "schema Events [id(36), version(1), byte_order(little)]; "
                "message Event { int64 event_time; int32 value; string event_id; string region; }");
            std::string rfl = std::string("import schema \"") + schema_path.generic_string() + R"("
rule "Selected event" when
    Event(value >= 7) from entry-point "events"
then
end
)";
            check_equal(ruleforge_kb_load_rfl(kb, rfl.c_str()), RULES_FORGE_OK);

            auto create_session = [&]() {
                ruleforge_continuous_config_t config{};
                check_equal(ruleforge_continuous_config_init(&config), RULES_FORGE_OK);
                ruleforge_continuous_session_t session = nullptr;
                check_equal(ruleforge_continuous_session_create(kb, &config, &session),
                             RULES_FORGE_OK);
                return session;
            };
            auto verify_batch = [&](ruleforge_continuous_session_t session,
                                    ruleforge_continuous_result_t result) {
                check_not_null(result);
                check_equal(ruleforge_continuous_result_get_rules_fired(result), 2);
                ruleforge_continuous_metrics_t metrics{};
                check_equal(ruleforge_continuous_get_metrics(session, &metrics), RULES_FORGE_OK);
                check_equal(metrics.accepted_events, 2);
                check_equal(ruleforge_continuous_acknowledge(
                                 session, ruleforge_continuous_result_get_batch_id(result)),
                             RULES_FORGE_OK);
                check_equal(ruleforge_continuous_result_destroy(result), RULES_FORGE_OK);
            };

            char const* json =
                R"({"events":[{"event_id":"json-1","event_time":100,"value":7,"region":"west"},)"
                R"({"event_id":"json-2","event_time":101,"value":9,"region":"west"}],)"
                R"("ignored":[{"event_id":"json-3","event_time":102,"value":11,"region":"east"}]})";
            char const* json_path = "$.events[*]";
            auto json_complete = create_session();
            ruleforge_continuous_result_t result = nullptr;
            check_equal(ruleforge_continuous_push_encoded_batch(
                             json_complete, "Event", RULES_FORGE_FORMAT_JSON,
                             json, std::strlen(json),
                             json_path, "event_id", "event_time", "events", &result),
                         RULES_FORGE_OK);
            verify_batch(json_complete, result);
            check_equal(ruleforge_continuous_session_destroy(json_complete), RULES_FORGE_OK);

            auto json_stream_session = create_session();
            ruleforge_continuous_data_bind_stream_t stream = nullptr;
            check_equal(ruleforge_continuous_batch_stream_create(
                             json_stream_session, "Event", RULES_FORGE_FORMAT_JSON,
                             json_path, "event_id", "event_time", "events", &stream),
                         RULES_FORGE_OK);
            size_t json_split = std::strlen(json) / 2;
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, json, json_split), RULES_FORGE_OK);
            ruleforge_continuous_metrics_t pending_metrics{};
            check_equal(ruleforge_continuous_get_metrics(
                             json_stream_session, &pending_metrics), RULES_FORGE_OK);
            check_equal(pending_metrics.accepted_events, 0);
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, json + json_split, std::strlen(json) - json_split),
                         RULES_FORGE_OK);
            result = nullptr;
            check_equal(ruleforge_continuous_data_bind_stream_finish(stream, &result),
                         RULES_FORGE_OK);
            verify_batch(json_stream_session, result);
            check_equal(ruleforge_continuous_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_session_destroy(json_stream_session),
                         RULES_FORGE_OK);

            char const* yaml =
                "events:\n"
                "  - event_id: yaml-1\n"
                "    event_time: 150\n"
                "    value: 7\n"
                "    region: west\n"
                "  - event_id: yaml-2\n"
                "    event_time: 151\n"
                "    value: 9\n"
                "    region: west\n"
                "ignored:\n"
                "  - event_id: yaml-3\n"
                "    event_time: 152\n"
                "    value: 11\n"
                "    region: east\n";
            char const* yaml_path = "/events/*";
            auto yaml_complete = create_session();
            result = nullptr;
            check_equal(ruleforge_continuous_push_encoded_batch(
                             yaml_complete, "Event", RULES_FORGE_FORMAT_YAML,
                             yaml, std::strlen(yaml),
                             yaml_path, "event_id", "event_time", "events", &result),
                         RULES_FORGE_OK);
            verify_batch(yaml_complete, result);
            check_equal(ruleforge_continuous_session_destroy(yaml_complete), RULES_FORGE_OK);

            auto yaml_stream_session = create_session();
            stream = nullptr;
            check_equal(ruleforge_continuous_batch_stream_create(
                             yaml_stream_session, "Event", RULES_FORGE_FORMAT_YAML,
                             yaml_path, "event_id", "event_time", "events", &stream),
                         RULES_FORGE_OK);
            size_t yaml_split = std::strlen(yaml) / 2;
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, yaml, yaml_split), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, yaml + yaml_split, std::strlen(yaml) - yaml_split),
                         RULES_FORGE_OK);
            result = nullptr;
            check_equal(ruleforge_continuous_data_bind_stream_finish(stream, &result),
                         RULES_FORGE_OK);
            verify_batch(yaml_stream_session, result);
            check_equal(ruleforge_continuous_data_bind_stream_destroy(stream),
                         RULES_FORGE_OK);
            check_equal(ruleforge_continuous_session_destroy(yaml_stream_session),
                         RULES_FORGE_OK);

            char const* csv =
                "event_id_s,event_time_n,value_n,region_s\n"
                "csv-1,200,7,west\ncsv-2,201,9,west\ncsv-3,202,11,east\n";
            char const* csv_path = "region == \"west\"";
            auto csv_complete = create_session();
            result = nullptr;
            check_equal(ruleforge_continuous_push_encoded_batch(
                             csv_complete, "Event", RULES_FORGE_FORMAT_CSV,
                             csv, std::strlen(csv),
                             csv_path, "event_id", "event_time", "events", &result),
                         RULES_FORGE_OK);
            verify_batch(csv_complete, result);
            check_equal(ruleforge_continuous_session_destroy(csv_complete), RULES_FORGE_OK);

            auto csv_stream_session = create_session();
            stream = nullptr;
            check_equal(ruleforge_continuous_batch_stream_create(
                             csv_stream_session, "Event", RULES_FORGE_FORMAT_CSV,
                             csv_path, "event_id", "event_time", "events", &stream),
                         RULES_FORGE_OK);
            size_t csv_split = std::strlen(csv) / 2;
            check_equal(ruleforge_continuous_data_bind_stream_feed(stream, csv, csv_split),
                         RULES_FORGE_OK);
            check_equal(ruleforge_continuous_get_metrics(
                             csv_stream_session, &pending_metrics), RULES_FORGE_OK);
            check_equal(pending_metrics.accepted_events, 0);
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, csv + csv_split, std::strlen(csv) - csv_split),
                         RULES_FORGE_OK);
            result = nullptr;
            check_equal(ruleforge_continuous_data_bind_stream_finish(stream, &result),
                         RULES_FORGE_OK);
            verify_batch(csv_stream_session, result);
            check_equal(ruleforge_continuous_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_session_destroy(csv_stream_session),
                         RULES_FORGE_OK);

            char const* xml =
                "<root><events>"
                "<event><event_id>xml-1</event_id><event_time>300</event_time><value>7</value><region>west</region></event>"
                "<event><event_id>xml-2</event_id><event_time>301</event_time><value>9</value><region>west</region></event>"
                "</events><ignored><event><event_id>xml-3</event_id><event_time>302</event_time><value>11</value><region>east</region></event></ignored></root>";
            char const* xml_path = "/root/events/event";
            auto xml_complete = create_session();
            result = nullptr;
            check_equal(ruleforge_continuous_push_encoded_batch(
                             xml_complete, "Event", RULES_FORGE_FORMAT_XML,
                             xml, std::strlen(xml),
                             xml_path, "event_id", "event_time", "events", &result),
                         RULES_FORGE_OK);
            verify_batch(xml_complete, result);
            check_equal(ruleforge_continuous_session_destroy(xml_complete), RULES_FORGE_OK);

            auto xml_stream_session = create_session();
            stream = nullptr;
            check_equal(ruleforge_continuous_batch_stream_create(
                             xml_stream_session, "Event", RULES_FORGE_FORMAT_XML,
                             xml_path, "event_id", "event_time", "events", &stream),
                         RULES_FORGE_OK);
            size_t xml_split = std::strlen(xml) / 2;
            check_equal(ruleforge_continuous_data_bind_stream_feed(stream, xml, xml_split),
                         RULES_FORGE_OK);
            check_equal(ruleforge_continuous_get_metrics(
                             xml_stream_session, &pending_metrics), RULES_FORGE_OK);
            check_equal(pending_metrics.accepted_events, 0);
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, xml + xml_split, std::strlen(xml) - xml_split),
                         RULES_FORGE_OK);
            result = nullptr;
            check_equal(ruleforge_continuous_data_bind_stream_finish(stream, &result),
                         RULES_FORGE_OK);
            verify_batch(xml_stream_session, result);
            check_equal(ruleforge_continuous_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_session_destroy(xml_stream_session),
                         RULES_FORGE_OK);

            auto invalid_metadata_session = create_session();
            stream = nullptr;
            check_equal(ruleforge_continuous_batch_stream_create(
                             invalid_metadata_session, "Event", RULES_FORGE_FORMAT_JSON,
                             "$[*]", "event_id", "event_time", "events", &stream),
                         RULES_FORGE_OK);
            char const* invalid_metadata_json =
                R"([{"event_id":"","event_time":400,"value":7,"region":"west"}])";
            check_equal(ruleforge_continuous_data_bind_stream_feed(
                             stream, invalid_metadata_json, std::strlen(invalid_metadata_json)),
                         RULES_FORGE_ERROR_INVALID_ARGUMENT);
            ruleforge_continuous_metrics_t failed_metrics{};
            check_equal(ruleforge_continuous_get_metrics(
                             invalid_metadata_session, &failed_metrics), RULES_FORGE_OK);
            check_equal(failed_metrics.accepted_events, 0);
            result = reinterpret_cast<ruleforge_continuous_result_t>(stream);
            check_equal(ruleforge_continuous_data_bind_stream_finish(stream, &result),
                         RULES_FORGE_ERROR_INVALID_ARGUMENT);
            check_null(result);
            check_equal(ruleforge_continuous_data_bind_stream_destroy(stream), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_session_destroy(invalid_metadata_session),
                         RULES_FORGE_OK);

            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            std::filesystem::remove(schema_path);
            ruleforge_cleanup();
        }
    }

    group("Native CMeta Types, Functions & Quotas") {
        it("rejects foreign handles and invalid sizes without mutating either session") {
            check_equal(ruleforge_init(), RULES_FORGE_OK);
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            check_equal(ruleforge_kb_load_rfl(kb, R"(
                declare Item value: long end
                rule "check" when Item(value > 0) then end
            )"), RULES_FORGE_OK);
            uint32_t id = 0;
            check_equal(ruleforge_kb_find_type_id(kb, "Item", &id), RULES_FORGE_OK);
            ruleforge_stateful_session_t first = nullptr, second = nullptr;
            check_equal(ruleforge_session_create(kb, &first), RULES_FORGE_OK);
            check_equal(ruleforge_session_create(kb, &second), RULES_FORGE_OK);
            ruleforge_fact_t a = nullptr, b = nullptr;
            int64_t value = 2;
            check_equal(ruleforge_session_insert_cmeta(first, id, &value, sizeof(value), &a), RULES_FORGE_OK);
            value = 3;
            check_equal(ruleforge_session_insert_cmeta(second, id, &value, sizeof(value), &b), RULES_FORGE_OK);
            value = 12;
            check_equal(ruleforge_session_update_cmeta(first, b, &value, sizeof(value)),
                        RULES_FORGE_ERROR_INVALID_ARGUMENT);
            check_equal(ruleforge_session_retract(first, b), RULES_FORGE_ERROR_INVALID_ARGUMENT);
            check_equal(ruleforge_session_get_fact_count(first), 1);
            check_equal(ruleforge_session_get_fact_count(second), 1);
            int64_t read = 0;
            check_equal(read_field_sint(b, "value", read), RULES_FORGE_OK);
            check_equal(read, int64_t{3});
            check_equal(ruleforge_session_update_cmeta(first, a, &value, sizeof(value) - 1),
                        RULES_FORGE_ERROR_INVALID_ARGUMENT);
            check_equal(ruleforge_session_update_cmeta(first, a, &value, sizeof(value)), RULES_FORGE_OK);
            check_equal(read_field_sint(a, "value", read), RULES_FORGE_OK);
            check_equal(read, value);
            check_equal(ruleforge_session_destroy(second), RULES_FORGE_OK);
            check_equal(ruleforge_session_destroy(first), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            check_equal(ruleforge_cleanup(), RULES_FORGE_OK);
        }

        it("matches untouched native fields after a partial RHS update") {
            check_equal(ruleforge_init(), RULES_FORGE_OK);
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            check_equal(ruleforge_kb_load_rfl(kb, R"(
                declare Item a: long b: long end
                rule "change" when $i: Item(a == 1) then update $i { a = 2 } end
                rule "observe" when Item(a == 2 && b == 7) then end
            )"), RULES_FORGE_OK);
            uint32_t id = 0;
            check_equal(ruleforge_kb_find_type_id(kb, "Item", &id), RULES_FORGE_OK);
            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            int64_t item[] = {1, 7};
            check_equal(ruleforge_session_insert_cmeta(session, id, item, sizeof(item), nullptr),
                        RULES_FORGE_OK);
            int fired = 0;
            check_equal(ruleforge_session_fire_all_rules(session, 10, &fired), RULES_FORGE_OK);
            check_equal(fired, 2);
            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            check_equal(ruleforge_cleanup(), RULES_FORGE_OK);
        }

        it("preserves absent fields and owned strings in results after closing the session and KB") {
            check_equal(ruleforge_init(), RULES_FORGE_OK);
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);
            check_equal(ruleforge_kb_load_rfl(kb, R"(
                declare Item value: long end
                declare Alert label: String missing: long end
                rule "emit" when Item() from entry-point "items"
                then insert Alert { label = "saved" } end
            )"), RULES_FORGE_OK);
            uint32_t id = 0;
            check_equal(ruleforge_kb_find_type_id(kb, "Item", &id), RULES_FORGE_OK);
            ruleforge_continuous_config_t cfg{};
            check_equal(ruleforge_continuous_config_init(&cfg), RULES_FORGE_OK);
            char const* outputs[] = {"Alert"};
            cfg.output_fact_types = outputs;
            cfg.output_fact_type_count = 1;
            ruleforge_continuous_session_t session = nullptr;
            check_equal(ruleforge_continuous_session_create(kb, &cfg, &session), RULES_FORGE_OK);
            int64_t item = 1;
            ruleforge_continuous_result_t result = nullptr;
            check_equal(ruleforge_continuous_push_cmeta(session, id, &item, sizeof(item),
                                                       "test", "items", 10, &result), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            ruleforge_fact_t fact = nullptr;
            check_equal(ruleforge_continuous_result_get_output(result, 0, &fact), RULES_FORGE_OK);
            std::string label;
            check_equal(read_field_string(fact, "label", label), RULES_FORGE_OK);
            check_equal(label, "saved");
            int64_t missing = 0;
            check_equal(read_field_sint(fact, "missing", missing), RULES_FORGE_ERROR_INVALID_ARGUMENT);
            check_equal(ruleforge_continuous_result_destroy(result), RULES_FORGE_OK);
            check_equal(ruleforge_cleanup(), RULES_FORGE_OK);
        }

        it("registers CMeta structs and functions, inserts/updates/retracts zero-copy facts") {
            check_equal(ruleforge_init(), RULES_FORGE_OK);
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            uint32_t order_type_id = 0;
            check_equal(ruleforge_kb_register_cmeta_type(
                            kb, cmeta_reflected_data(NativeOrder), &order_type_id),
                        RULES_FORGE_OK);
            check_greater(order_type_id, 0u);

            uint32_t found_id = 0;
            check_equal(ruleforge_kb_find_type_id(kb, "NativeOrder", &found_id), RULES_FORGE_OK);
            check_equal(found_id, order_type_id);

            cmeta_data_desc const* looked_up = nullptr;
            check_equal(ruleforge_kb_get_type_desc(kb, order_type_id, &looked_up), RULES_FORGE_OK);
            check_equal(looked_up, cmeta_reflected_data(NativeOrder));

            double threshold = 500.0;
            check_equal(ruleforge_kb_register_cmeta_function(
                            kb, &kIsVipFuncDesc, invoke_is_vip_order, &threshold),
                        RULES_FORGE_OK);

            char const* rfl = R"(
                declare VipAlert
                    order_id: long
                    total: double
                end

                rule "Flag VIP NativeOrder"
                when
                    $o : NativeOrder(urgent == true)
                    eval(native.is_vip_order($o.amount, $o.priority))
                then
                    insert VipAlert { order_id = $o.id, total = $o.amount }
                end

                query AllAlerts() returns ($a: VipAlert)
                    $a : VipAlert()
                end
            )";
            check_equal(ruleforge_kb_load_rfl(kb, rfl), RULES_FORGE_OK);

            // TypeId must remain invariant after ruleforge_kb_load_rfl.
            uint32_t post_load_id = 0;
            check_equal(ruleforge_kb_find_type_id(kb, "NativeOrder", &post_load_id), RULES_FORGE_OK);
            check_equal(post_load_id, order_type_id);

            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);

            // Insert single native struct
            NativeOrder o1{101, 250.0, 1, true};
            ruleforge_fact_t f1 = nullptr;
            check_equal(ruleforge_session_insert_cmeta(
                            session, order_type_id, &o1, sizeof(o1), &f1),
                        RULES_FORGE_OK);
            check_not_null(f1);
            check_equal(std::string(ruleforge_fact_get_type_name(f1)), std::string("NativeOrder"));

            // Zero-copy struct view
            cmeta_data_desc const* fact_desc = nullptr;
            void const* fact_data = nullptr;
            size_t fact_size = 0;
            check_equal(ruleforge_fact_get_cmeta(f1, &fact_desc, &fact_data, &fact_size), RULES_FORGE_OK);
            check_equal(fact_desc, cmeta_reflected_data(NativeOrder));
            check_equal(fact_size, sizeof(NativeOrder));
            auto const* view = static_cast<NativeOrder const*>(fact_data);
            check_equal(view->id, int64_t{101});
            check_within(view->amount, 250.0, 1e-9);
            check_equal(view->priority, 1);
            check_true(view->urgent);

            // Zero-copy field pointer points directly inside native_payload
            cmeta_data_desc const* amt_desc = nullptr;
            void const* amt_data = nullptr;
            size_t amt_size = 0;
            check_equal(ruleforge_fact_get_field_cmeta(f1, "amount", &amt_desc, &amt_data, &amt_size),
                        RULES_FORGE_OK);
            check_equal(amt_data, static_cast<void const*>(&view->amount));
            check_equal(amt_size, sizeof(double));

            // Batch insert
            NativeOrder batch[2] = {
                {102, 750.0, 3, true},
                {103, 900.0, 3, false},
            };
            ruleforge_fact_t batch_handles[2] = {};
            check_equal(ruleforge_session_insert_cmeta_batch(
                            session, order_type_id, batch, sizeof(NativeOrder), 2, batch_handles),
                        RULES_FORGE_OK);
            check_equal(ruleforge_session_get_fact_count(session), 3);

            int fired = 0;
            check_equal(ruleforge_session_fire_all_rules(session, -1, &fired), RULES_FORGE_OK);
            check_equal(fired, 1);

            // Update o1 in-place so it now satisfies is_vip_order
            NativeOrder o1_updated{101, 600.0, 2, true};
            check_equal(ruleforge_session_update_cmeta(
                            session, f1, &o1_updated, sizeof(o1_updated)),
                        RULES_FORGE_OK);
            check_equal(ruleforge_session_fire_all_rules(session, -1, &fired), RULES_FORGE_OK);
            check_equal(fired, 1);

            // Retract batch_handles[1]
            check_equal(ruleforge_session_retract(session, batch_handles[1]), RULES_FORGE_OK);

            ruleforge_query_result_t qres = nullptr;
            check_equal(ruleforge_session_query(session, "AllAlerts", nullptr, 0, &qres), RULES_FORGE_OK);
            check_equal(ruleforge_query_result_get_size(qres), 2);
            check_equal(ruleforge_query_result_destroy(qres), RULES_FORGE_OK);

            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            check_equal(ruleforge_cleanup(), RULES_FORGE_OK);
        }

        it("pushes native CMeta events into ContinuousSession and enforces NativeFactStore quota") {
            check_equal(ruleforge_init(), RULES_FORGE_OK);
            ruleforge_knowledge_base_t kb = nullptr;
            check_equal(ruleforge_kb_create(&kb), RULES_FORGE_OK);

            uint32_t order_type_id = 0;
            check_equal(ruleforge_kb_register_cmeta_type(
                            kb, cmeta_reflected_data(NativeOrder), &order_type_id),
                        RULES_FORGE_OK);

            char const* rfl = R"(
                declare Alert
                    order_id: long
                end

                rule "Urgent Stream Order"
                when
                    $o : NativeOrder(urgent == true && amount >= 100.0) from entry-point "orders"
                then
                    insert Alert { order_id = $o.id }
                end
            )";
            check_equal(ruleforge_kb_load_rfl(kb, rfl), RULES_FORGE_OK);

            // 1. ContinuousSession zero-serialization push_cmeta
            ruleforge_continuous_config_t config{};
            check_equal(ruleforge_continuous_config_init(&config), RULES_FORGE_OK);
            char const* outputs[] = {"Alert"};
            config.output_fact_types = outputs;
            config.output_fact_type_count = 1;
            ruleforge_continuous_session_t csession = nullptr;
            check_equal(ruleforge_continuous_session_create(kb, &config, &csession), RULES_FORGE_OK);

            NativeOrder ev{42, 199.5, 2, true};
            ruleforge_continuous_result_t cres = nullptr;
            check_equal(ruleforge_continuous_push_cmeta(
                            csession, order_type_id, &ev, sizeof(ev),
                            "ord-42", "orders", 1000, &cres),
                        RULES_FORGE_OK);
            check_equal(ruleforge_continuous_result_get_rules_fired(cres), 1);
            check_equal(ruleforge_continuous_result_get_output_count(cres), 1);
            ruleforge_fact_t out_fact = nullptr;
            check_equal(ruleforge_continuous_result_get_output(cres, 0, &out_fact), RULES_FORGE_OK);
            int64_t out_id = 0;
            check_equal(read_field_sint(out_fact, "order_id", out_id), RULES_FORGE_OK);
            check_equal(out_id, int64_t{42});
            check_equal(ruleforge_continuous_result_destroy(cres), RULES_FORGE_OK);
            check_equal(ruleforge_continuous_session_destroy(csession), RULES_FORGE_OK);

            // 2. Hard NativeFactStore memory quota -> RULES_FORGE_ERROR_RESOURCE_LIMIT
            ruleforge_stateful_session_t session = nullptr;
            check_equal(ruleforge_session_create(kb, &session), RULES_FORGE_OK);
            check_equal(ruleforge_session_set_max_memory_bytes(session, 512), RULES_FORGE_OK);

            ruleforge_status_t limit_status = RULES_FORGE_OK;
            for (int i = 0; i < 64; ++i) {
                NativeOrder item{i, 10.0, 1, false};
                limit_status = ruleforge_session_insert_cmeta(
                    session, order_type_id, &item, sizeof(item), nullptr);
                if (limit_status != RULES_FORGE_OK) break;
            }
            check_equal(limit_status, RULES_FORGE_ERROR_RESOURCE_LIMIT);

            check_equal(ruleforge_session_destroy(session), RULES_FORGE_OK);
            check_equal(ruleforge_kb_destroy(kb), RULES_FORGE_OK);
            check_equal(ruleforge_cleanup(), RULES_FORGE_OK);
        }
    }
}
