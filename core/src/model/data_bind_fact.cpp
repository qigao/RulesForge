#include "model/data_bind_fact.hpp"
#include "model/fact.hpp"

#include <optional>
#include <stdexcept>
#include <string_view>

namespace rulesforge {

static void require_data_bind_value(DataBindStatus status, char const *kind) {
  if (status == DATA_BIND_OK)
    return;
  char const *status_name = data_bind_status_name(status);
  throw std::runtime_error(std::string("Failed to extract DataBind ") + kind + ": " +
                           (status_name ? status_name : "unknown DataBind error"));
}

static std::optional<DataBindSchemaField>
find_data_bind_field(DataBind *codec, std::string const &type_name, std::string_view field_name) {
  if (!codec || type_name.empty())
    return std::nullopt;
  size_t const field_count = data_bind_schema_field_count(codec, type_name.c_str());
  for (size_t index = 0; index < field_count; ++index) {
    DataBindSchemaField field = DATA_BIND_SCHEMA_FIELD_INIT;
    if (data_bind_schema_field_at(codec, type_name.c_str(), index, &field) && field.name &&
        field_name == field.name) {
      return field;
    }
  }
  return std::nullopt;
}

static std::string child_declared_type(DataBindSchemaField const &field,
                                       DataBindValueKind value_kind) {
  char const *type = field.type;
  if (value_kind == DATA_BIND_VALUE_LIST || value_kind == DATA_BIND_VALUE_SET) {
    type = field.inner_type;
  } else if (value_kind == DATA_BIND_VALUE_MAP) {
    type = field.value_type;
  }
  return type ? std::string(type) : std::string();
}

static bool enum_item_matches(EnumNumericValue const &value, char const *text) {
  auto parsed = parse_enum_numeric(text, std::holds_alternative<uint64_t>(value));
  return parsed && *parsed == value;
}

static ConstraintValue data_bind_enum_to_constraint(DataBind *codec, std::string const &enum_type,
                                                    DataBindValue const *value) {
  EnumNumericValue numeric;
  switch (data_bind_value_kind(value)) {
  case DATA_BIND_VALUE_INT: {
    int32_t extracted = 0;
    require_data_bind_value(data_bind_value_get_int32(value, &extracted), "enum");
    numeric = static_cast<int64_t>(extracted);
    break;
  }
  case DATA_BIND_VALUE_INT64: {
    int64_t extracted = 0;
    require_data_bind_value(data_bind_value_get_int64(value, &extracted), "enum");
    numeric = extracted;
    break;
  }
  case DATA_BIND_VALUE_UINT64: {
    uint64_t extracted = 0;
    require_data_bind_value(data_bind_value_get_uint64(value, &extracted), "enum");
    numeric = extracted;
    break;
  }
  default:
    throw std::runtime_error("DataBind enum value is not an integer kind");
  }

  std::string item_name;
  size_t const item_count = data_bind_schema_enum_item_count(codec, enum_type.c_str());
  for (size_t index = 0; index < item_count; ++index) {
    DataBindSchemaEnumItem item = DATA_BIND_SCHEMA_ENUM_ITEM_INIT;
    if (data_bind_schema_enum_item_at(codec, enum_type.c_str(), index, &item) && item.name &&
        enum_item_matches(numeric, item.value)) {
      item_name = item.name;
      break;
    }
  }
  return EnumValue{enum_type, std::move(numeric), std::move(item_name)};
}

ConstraintValue data_bind_value_to_constraint(DataBindValue const *value, DataBind *codec,
                                              std::string const &declared_type) {
  if (!value) {
    return NilValue{};
  }

  auto const kind = data_bind_value_kind(value);
  // Collection fields pass their element or mapped type to this converter.
  // Interpret that type at the children, even when the collection is empty.
  bool const collection = kind == DATA_BIND_VALUE_LIST || kind == DATA_BIND_VALUE_SET ||
                          kind == DATA_BIND_VALUE_MAP;
  if (!collection && codec && !declared_type.empty() &&
      data_bind_schema_enum_item_count(codec, declared_type.c_str()) != 0) {
    return data_bind_enum_to_constraint(codec, declared_type, value);
  }

  switch (kind) {
  case DATA_BIND_VALUE_NULL:
    return NilValue{};
  case DATA_BIND_VALUE_INT: {
    int32_t extracted = 0;
    require_data_bind_value(data_bind_value_get_int32(value, &extracted), "int32");
    return static_cast<int64_t>(extracted);
  }
  case DATA_BIND_VALUE_INT64: {
    int64_t extracted = 0;
    require_data_bind_value(data_bind_value_get_int64(value, &extracted), "int64");
    return extracted;
  }
  case DATA_BIND_VALUE_UINT64: {
    uint64_t extracted = 0;
    require_data_bind_value(data_bind_value_get_uint64(value, &extracted), "uint64");
    return extracted;
  }
  case DATA_BIND_VALUE_DOUBLE: {
    double extracted = 0.0;
    require_data_bind_value(data_bind_value_get_double(value, &extracted), "double");
    return extracted;
  }
  case DATA_BIND_VALUE_BOOL: {
    int extracted = 0;
    require_data_bind_value(data_bind_value_get_bool(value, &extracted), "bool");
    return extracted != 0;
  }
  case DATA_BIND_VALUE_STRING: {
    char const *text = nullptr;
    size_t length = 0;
    require_data_bind_value(data_bind_value_get_string(value, &text, &length), "string");
    return std::string(text ? text : "", length);
  }
  case DATA_BIND_VALUE_BYTES: {
    size_t length = 0;
    uint8_t const *bytes = nullptr;
    require_data_bind_value(data_bind_value_get_bytes(value, &bytes, &length), "bytes");
    BytesValue result;
    if (length != 0)
      result.bytes.assign(bytes, bytes + length);
    return result;
  }
  case DATA_BIND_VALUE_OBJECT: {
    auto map = std::make_shared<ValueMap>();
    size_t field_count = data_bind_value_field_count(value);
    for (size_t i = 0; i < field_count; ++i) {
      char const *name = data_bind_value_field_name(value, i);
      DataBindValue const *child = data_bind_value_field_at(value, i);
      if (name) {
        std::string nested_type;
        if (auto field = find_data_bind_field(codec, declared_type, name)) {
          nested_type = child_declared_type(*field, data_bind_value_kind(child));
        }
        map->entries[std::string(name)] = data_bind_value_to_constraint(child, codec, nested_type);
      }
    }
    return map;
  }
  case DATA_BIND_VALUE_LIST: {
    auto list = std::make_shared<TypedList>();
    size_t count = data_bind_value_count(value);
    list->values.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      list->values.push_back(
          data_bind_value_to_constraint(data_bind_value_at(value, i), codec, declared_type));
    }
    return list;
  }
  case DATA_BIND_VALUE_SET: {
    auto set = std::make_shared<ValueSet>();
    size_t count = data_bind_value_count(value);
    for (size_t i = 0; i < count; ++i) {
      set->values.insert(
          data_bind_value_to_constraint(data_bind_value_at(value, i), codec, declared_type));
    }
    return set;
  }
  case DATA_BIND_VALUE_MAP: {
    auto map = std::make_shared<ValueMap>();
    size_t count = data_bind_value_count(value);
    for (size_t i = 0; i < count; ++i) {
      DataBindMapEntry entry = data_bind_value_map_entry_at(value, i);
      if (entry.key) {
        map->entries[std::string(entry.key)] =
            data_bind_value_to_constraint(entry.value, codec, declared_type);
      }
    }
    return map;
  }
  case DATA_BIND_VALUE_UUID: {
    UuidValue uuid{};
    require_data_bind_value(data_bind_value_get_uuid(value, uuid.data()), "UUID");
    return uuid;
  }
  case DATA_BIND_VALUE_DATETIME: {
    DataBindDateTime extracted{};
    require_data_bind_value(data_bind_value_get_datetime(value, &extracted), "datetime");
    return DateTimeValue{extracted.year,        extracted.month,     extracted.day,
                         extracted.hour,        extracted.minute,    extracted.second,
                         extracted.millisecond, extracted.tz_offset, extracted.has_tz != 0};
  }
  case DATA_BIND_VALUE_DATE: {
    DataBindDate extracted{};
    require_data_bind_value(data_bind_value_get_date(value, &extracted), "date");
    return DateValue{extracted.year, extracted.month, extracted.day};
  }
  case DATA_BIND_VALUE_TIME: {
    DataBindTime extracted{};
    require_data_bind_value(data_bind_value_get_time(value, &extracted), "time");
    return TimeValue{extracted.hour, extracted.minute, extracted.second, extracted.millisecond};
  }
  case DATA_BIND_VALUE_DURATION: {
    int64_t extracted = 0;
    require_data_bind_value(data_bind_value_get_duration_milliseconds(value, &extracted),
                            "duration");
    return DurationValue{extracted};
  }
  case DATA_BIND_VALUE_DECIMAL: {
    DataBindDecimal extracted{};
    require_data_bind_value(data_bind_value_get_decimal(value, &extracted), "decimal");
    return DecimalValue{extracted.mantissa, extracted.scale};
  }
  case DATA_BIND_VALUE_BIGINT: {
    char const *text = nullptr;
    size_t length = 0;
    require_data_bind_value(data_bind_value_get_bigint(value, &text, &length), "bigint");
    return BigIntValue{std::string(text ? text : "", length)};
  }
  case DATA_BIND_VALUE_MONEY: {
    DataBindMoney extracted{};
    require_data_bind_value(data_bind_value_get_money(value, &extracted), "money");
    size_t currency_length = 0;
    while (currency_length < sizeof(extracted.currency) &&
           extracted.currency[currency_length] != '\0')
      ++currency_length;
    return MoneyValue{DecimalValue{extracted.amount.mantissa, extracted.amount.scale},
                      std::string(extracted.currency, currency_length)};
  }
  }

  return NilValue{};
}

bool populate_fact_from_data_bind_value(Fact &fact, DataBindValue const *value,
                                       DataBind *codec, char const *fact_type) {
  if (!value || data_bind_value_kind(value) != DATA_BIND_VALUE_OBJECT) {
    return false;
  }

  size_t field_count = data_bind_value_field_count(value);
  for (size_t i = 0; i < field_count; ++i) {
    char const *name = data_bind_value_field_name(value, i);
    DataBindValue const *child = data_bind_value_field_at(value, i);
    if (name) {
      std::string declared_type;
      if (auto field = find_data_bind_field(codec, fact_type ? fact_type : "", name)) {
        declared_type = child_declared_type(*field, data_bind_value_kind(child));
      }
      fact.fields[name] = data_bind_value_to_constraint(child, codec, declared_type);
    }
  }
  return true;
}

} // namespace rulesforge
