#include "model/fact.hpp"
#include "model/value_types.hpp"
#include "runtime/schema_validator.hpp"
#include "tinytest.hpp"

#include <limits>
#include <set>
#include <type_traits>
#include <unordered_set>

static_assert(ConstraintValueMember<UuidValue>);
static_assert(ConstraintValueMember<UuidValue>);
static_assert(ConstraintValueMember<bool>);
static_assert(ConstraintValueMember<bool>);
static_assert(ConstraintValueMember<uint64_t>);
static_assert(ConstraintValueMember<BytesValue>);
static_assert(ConstraintValueMember<EnumValue>);
static_assert(ConstraintValueMember<DateTimeValue>);
static_assert(ConstraintValueMember<DateValue>);
static_assert(ConstraintValueMember<TimeValue>);
static_assert(ConstraintValueMember<DurationValue>);
static_assert(ConstraintValueMember<DecimalValue>);
static_assert(ConstraintValueMember<BigIntValue>);
static_assert(ConstraintValueMember<MoneyValue>);

suite("ConstraintValue") {
    it("decodes exact enum member numbers and rejects invalid or overflowing spellings") {
        auto minimum = parse_enum_numeric("-9223372036854775808", false);
        auto maximum = parse_enum_numeric("18446744073709551615", true);
        auto hex = parse_enum_numeric("0xFF", false);
        check(minimum.has_value());
        check(maximum.has_value());
        check(hex.has_value());
        if (minimum) check(*minimum == EnumNumericValue{int64_t{-9223372036854775807LL - 1}});
        if (maximum) check(*maximum == EnumNumericValue{uint64_t{18446744073709551615ULL}});
        if (hex) check(*hex == EnumNumericValue{int64_t{255}});
        check(!parse_enum_numeric("9223372036854775808", false));
        check(!parse_enum_numeric("18446744073709551616", true));
        check(!parse_enum_numeric("-1", true));
        check(!parse_enum_numeric("12junk", false));
    }

    it("normalizes enum values within each exact backing range") {
        struct Range {
            EnumBackingType backing;
            int64_t minimum;
            uint64_t maximum;
        };
        Range const ranges[] = {
            {EnumBackingType::Int8, INT8_MIN, INT8_MAX},
            {EnumBackingType::UInt8, 0, UINT8_MAX},
            {EnumBackingType::Int16, INT16_MIN, INT16_MAX},
            {EnumBackingType::UInt16, 0, UINT16_MAX},
            {EnumBackingType::Int32, INT32_MIN, INT32_MAX},
            {EnumBackingType::UInt32, 0, UINT32_MAX},
            {EnumBackingType::Int64, INT64_MIN, INT64_MAX},
            {EnumBackingType::UInt64, 0, UINT64_MAX},
        };
        for (auto const& range : ranges) {
            auto minimum = normalize_enum_numeric(range.minimum, range.backing);
            auto maximum = normalize_enum_numeric(range.maximum, range.backing);
            check(minimum.has_value());
            check(maximum.has_value());
            if (range.backing == EnumBackingType::UInt64) {
                check(*minimum == EnumNumericValue{uint64_t{0}});
                check(*maximum == EnumNumericValue{range.maximum});
            } else {
                check(*minimum == EnumNumericValue{range.minimum});
                check(*maximum == EnumNumericValue{static_cast<int64_t>(range.maximum)});
            }
            if (range.minimum > std::numeric_limits<int64_t>::min())
                check(!normalize_enum_numeric(range.minimum - 1, range.backing));
            if (range.maximum < std::numeric_limits<uint64_t>::max())
                check(!normalize_enum_numeric(range.maximum + 1, range.backing));
        }
    }

    group("bool") {
        it("stores booleans without collapsing them into integers") {
            ConstraintValue enabled{true};
            ConstraintValue disabled{false};
            ConstraintValue integer{int64_t{1}};

            check(std::holds_alternative<bool>(enabled));
            check(std::get<bool>(enabled));
            check(!std::get<bool>(disabled));
            check(!ConstraintValueEquals{}(enabled, integer));
            std::string enabled_text = to_string(enabled);
            std::string disabled_text = to_string(disabled);
            check_equal(enabled_text.c_str(), "true");
            check_equal(disabled_text.c_str(), "false");
        }

        it("compares and hashes boolean values by their boolean type") {
            ConstraintValue disabled{false};
            ConstraintValue enabled{true};
            std::set<ConstraintValue, ConstraintValueCompare> ordered;
            ordered.insert(enabled);
            ordered.insert(disabled);
            ordered.insert(enabled);

            check_equal(ordered.size(), 2);
            check(ConstraintValueEquals{}(*ordered.begin(), disabled));

            std::unordered_set<ConstraintValue, ConstraintValueHasher, ConstraintValueEquals> hashed;
            hashed.insert(disabled);
            hashed.insert(enabled);
            hashed.insert(enabled);
            check_equal(hashed.size(), 2);
        }

        it("validates only boolean values against boolean schema fields") {
            ParsedDeclaration declaration;
            declaration.type_name = "Switch";
            declaration.fields.push_back(ParsedField{"enabled", FT_Boolean, {}});
            std::vector<ParsedDeclaration> declarations{declaration};
            SchemaValidator validator(declarations);

            Fact valid;
            valid.type = "Switch";
            valid.fields["enabled"] = true;
            check(validator.validate(valid).empty());

            Fact integer;
            integer.type = "Switch";
            integer.fields["enabled"] = int64_t{1};
            auto errors = validator.validate(integer);
            check_equal(errors.size(), 1);
        }
    }

    group("UuidValue") {
        it("stores and copies UUID values without losing their type") {
            UuidValue uuid{};
            check_equal(
                uuid_parse_text("01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001", uuid.data()),
                SALTS_OK);

            ConstraintValue value{uuid};
            ConstraintValue copy = value;
            auto const* stored = std::get_if<UuidValue>(&copy);

            check_not_null(stored);
            check(uuid_equal(stored->data(), uuid.data()));
            check(value == copy);
        }

        it("compares and hashes UUID values by their 16 bytes") {
            UuidValue lower{};
            UuidValue upper{};
            check_equal(
                uuid_parse_text("01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001", lower.data()),
                SALTS_OK);
            check_equal(
                uuid_parse_text("11890f3e-5c5a-7cc2-9f2b-8b7f47f0c001", upper.data()),
                SALTS_OK);

            ConstraintValue lower_value{lower};
            ConstraintValue upper_value{upper};
            std::set<ConstraintValue, ConstraintValueCompare> ordered;
            ordered.insert(upper_value);
            ordered.insert(lower_value);
            ordered.insert(lower_value);

            check_equal(ordered.size(), 2);
            check(ConstraintValueEquals{}(*ordered.begin(), lower_value));

            std::unordered_set<ConstraintValue, ConstraintValueHasher, ConstraintValueEquals> hashed;
            hashed.insert(lower_value);
            hashed.insert(upper_value);
            hashed.insert(lower_value);
            check_equal(hashed.size(), 2);
        }

        it("formats UUID values as canonical text") {
            UuidValue uuid{};
            char const* canonical = "01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001";
            check_equal(uuid_parse_text(canonical, uuid.data()), SALTS_OK);

            std::string text = to_string(ConstraintValue{uuid});
            check_equal(text.c_str(), canonical);
        }

        it("validates UUID values against UUID schema fields") {
            ParsedDeclaration declaration;
            declaration.type_name = "Message";
            declaration.fields.push_back(ParsedField{"id", FT_Uuid, {}});
            std::vector<ParsedDeclaration> declarations{declaration};
            SchemaValidator validator(declarations);

            UuidValue uuid{};
            check_equal(
                uuid_parse_text("01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001", uuid.data()),
                SALTS_OK);
            Fact fact;
            fact.type = "Message";
            fact.fields["id"] = uuid;

            check(validator.validate(fact).empty());
        }

        it("rejects string values for UUID schema fields") {
            ParsedDeclaration declaration;
            declaration.type_name = "Message";
            declaration.fields.push_back(ParsedField{"id", FT_Uuid, {}});
            std::vector<ParsedDeclaration> declarations{declaration};
            SchemaValidator validator(declarations);

            Fact fact;
            fact.type = "Message";
            fact.fields["id"] = std::string("01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001");

            auto errors = validator.validate(fact);
            check_equal(errors.size(), 1);
        }
    }

    group("DataBind scalar identities") {
        it("keeps each extended scalar as a distinct runtime type") {
            std::vector<ConstraintValue> values{
                uint64_t{UINT64_MAX},
                BytesValue{{0x41, 0x7a}},
                EnumValue{"Side", int64_t{2}, "Sell"},
                DateTimeValue{2026, 6, 28, 9, 30, 5, 123, 0, true},
                DateValue{2026, 6, 28},
                TimeValue{9, 30, 5, 123},
                DurationValue{5405250},
                DecimalValue{12345, 2},
                BigIntValue{"123456789012345678901234567890"},
                MoneyValue{DecimalValue{12345, 2}, "USD"},
            };

            std::unordered_set<ConstraintValue, ConstraintValueHasher, ConstraintValueEquals> unique;
            for (auto const& value : values) unique.insert(value);
            check_equal(unique.size(), values.size());
            auto const enum_text = to_string(values[2]);
            auto const datetime_text = to_string(values[3]);
            auto const date_text = to_string(values[4]);
            auto const time_text = to_string(values[5]);
            auto const decimal_text = to_string(values[7]);
            auto const money_text = to_string(values[9]);
            check_equal(enum_text.c_str(), "Sell");
            check_equal(datetime_text.c_str(), "2026-06-28T09:30:05.123Z");
            check_equal(date_text.c_str(), "2026-06-28");
            check_equal(time_text.c_str(), "09:30:05.123");
            check_equal(decimal_text.c_str(), "123.45");
            check_equal(money_text.c_str(), "USD 123.45");
        }

        it("validates extended scalars against exact schema field types") {
            ParsedDeclaration declaration;
            declaration.type_name = "ScalarFact";
            declaration.fields = {
                ParsedField{"counter", FT_UInt64, {}},
                ParsedField{"raw", FT_Bytes, {}},
                ParsedField{"side", FT_Enum, {}},
                ParsedField{"observed", FT_DateTime, {}},
                ParsedField{"day", FT_Date, {}},
                ParsedField{"clock", FT_Time, {}},
                ParsedField{"latency", FT_Duration, {}},
                ParsedField{"price", FT_Decimal, {}},
                ParsedField{"sequence", FT_BigInt, {}},
                ParsedField{"total", FT_Money, {}},
            };
            std::vector<ParsedDeclaration> declarations{declaration};
            SchemaValidator validator(declarations);

            Fact fact;
            fact.type = "ScalarFact";
            fact.fields["counter"] = uint64_t{UINT64_MAX};
            fact.fields["raw"] = BytesValue{{0x41, 0x7a}};
            fact.fields["side"] = EnumValue{"Side", int64_t{2}, "Sell"};
            fact.fields["observed"] = DateTimeValue{2026, 6, 28, 9, 30, 5, 123, 0, true};
            fact.fields["day"] = DateValue{2026, 6, 28};
            fact.fields["clock"] = TimeValue{9, 30, 5, 123};
            fact.fields["latency"] = DurationValue{5405250};
            fact.fields["price"] = DecimalValue{12345, 2};
            fact.fields["sequence"] = BigIntValue{"123456789012345678901234567890"};
            fact.fields["total"] = MoneyValue{DecimalValue{12345, 2}, "USD"};
            check(validator.validate(fact).empty());

            fact.fields["counter"] = int64_t{1};
            check_equal(validator.validate(fact).size(), 1);
        }
    }
}
