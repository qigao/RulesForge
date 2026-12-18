#ifndef SCHEMA_VALIDATOR_HPP
#define SCHEMA_VALIDATOR_HPP

#include "model/constraint_types.hpp"
#include "model/fact.hpp"
#include "model/rfl_parser_state.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <optional>

/**
 * @brief Structured validation error
 */
struct ValidationError {
    std::string fact_type;
    std::string field_name;
    std::string message;

    std::string to_string() const {
        if (field_name.empty()) {
            return "Type '" + fact_type + "': " + message;
        }
        return "Type '" + fact_type + "', field '" + field_name + "': " + message;
    }
};

/**
 * @brief PROD-002: Exception thrown when the schema rejects a fact or assignment
 */
class SchemaValidationException : public std::runtime_error {
public:
    explicit SchemaValidationException(std::vector<ValidationError> errors)
        : std::runtime_error(build_message(errors)), errors_(std::move(errors)) {}

    std::vector<ValidationError> const& get_errors() const noexcept { return errors_; }

private:
    static std::string build_message(std::vector<ValidationError> const& errors) {
        std::string msg = "Schema validation failed with " + std::to_string(errors.size()) + " error(s):";
        for (auto const& e : errors) {
            msg += "\n  - " + e.to_string();
        }
        return msg;
    }

    std::vector<ValidationError> errors_;
};

/**
 * @brief PROD-002: Schema validator for fact insertion
 *
 * Validates facts against declared type schemas before insertion.
 * Uses FieldType enum for O(1) type matching.
 */
class SchemaValidator {
public:
    explicit SchemaValidator(std::vector<ParsedDeclaration> const& declarations,
                             std::span<ParsedEnum const> enums = {}) {
        for (auto const& decl : declarations) {
            declarations_[decl.type_name] = &decl;
            short_name_declarations_[short_type_name(decl.type_name)].push_back(&decl);
        }
        for (auto const& enumeration : enums) {
            enum_declarations_.emplace(enumeration.enum_name, &enumeration);
        }
    }

    /**
     * @brief Validate a fact against its declared schema
     * @param fact The fact to validate
     * @return Vector of validation errors (empty if valid)
     */
    std::vector<ValidationError> validate(Fact const& fact) const {
        std::vector<ValidationError> errors;

        auto resolution = resolve_declaration(fact.type);
        if (resolution.is_ambiguous()) {
            errors.push_back({fact.type, "", build_ambiguous_type_message(fact.type, resolution.ambiguous_matches)});
            return errors;
        }

        ParsedDeclaration const* decl = resolution.declaration;
        if (!decl) {
            errors.push_back({fact.type, "", "Unknown fact type - no declaration found"});
            return errors;
        }

        for (auto const& field : decl->fields) {
            auto it = fact.fields.find(field.name);
            if (it == fact.fields.end()) {
                continue;  // Missing fields allowed
            }

            if (auto error = validate_field_value(field, it->second)) {
                errors.push_back({fact.type, field.name, std::move(*error)});
            }
        }

        return errors;
    }

    bool has_declaration(std::string const& type_name) const {
        auto resolution = resolve_declaration(type_name);
        return resolution.declaration != nullptr && !resolution.is_ambiguous();
    }

    // Normalize values before the session admits the rule-created fact.
    bool prepare_rhs_insert(Fact& fact) const {
        auto const* declaration = find_declaration(fact.type);
        if (!declaration) return false;
        for (auto const& field : declaration->fields) {
            auto it = fact.fields.find(field.name);
            if (it != fact.fields.end()) prepare_assignment(fact.type, field, it->second);
        }
        return true;
    }

    void prepare_rhs_update(Fact const& fact, std::string_view field_name,
                            ConstraintValue& value) const {
        if (auto const* field = find_field(fact.type, field_name)) {
            prepare_assignment(fact.type, *field, value);
            return;
        }
        throw SchemaValidationException(
            {{fact.type, std::string(field_name), "Unknown field on declared fact type"}});
    }

    std::string canonicalize_type_name(std::string const& type_name) const {
        auto resolution = resolve_declaration(type_name);
        if (resolution.is_ambiguous()) {
            throw std::runtime_error(build_ambiguous_type_message(type_name, resolution.ambiguous_matches));
        }
        if (resolution.declaration) {
            return resolution.declaration->type_name;
        }
        return type_name;
    }

private:
    friend class QueryEngine;

    static void coerce_numeric(FieldType target, ConstraintValue& value) {
        if (auto const* real = std::get_if<double>(&value); real && (target == FT_Int || target == FT_Long)) {
            constexpr double min_i64 = static_cast<double>(std::numeric_limits<int64_t>::min());
            constexpr double max_i64_exclusive = -min_i64;
            if (*real >= min_i64 && *real < max_i64_exclusive && std::trunc(*real) == *real) {
                value = static_cast<int64_t>(*real);
            }
        } else if (auto const* integer = std::get_if<int64_t>(&value)) {
            switch (target) {
                case FT_Double:
                case FT_Float:
                    value = static_cast<double>(*integer);
                    break;
                case FT_UInt64:
                    if (*integer >= 0) value = static_cast<uint64_t>(*integer);
                    break;
                case FT_Duration:
                    value = DurationValue{*integer};
                    break;
                default:
                    break;
            }
        }
    }

    enum class CollectionTypes { NamedEnums, All };

    void prepare_assignment(std::string const& fact_type, ParsedField const& field,
                            ConstraintValue& value, CollectionTypes types = CollectionTypes::NamedEnums) const {
        coerce_numeric(field.type, value);
        if (auto error = validate_field_value(field, value, types)) {
            throw SchemaValidationException({{fact_type, field.name, std::move(*error)}});
        }
    }

    static std::string type_mismatch(ConstraintValue const& value, std::string_view expected) {
        return "Type mismatch - expected '" + std::string(expected) +
               "', got '" + get_value_type_name(value) + "'";
    }

    std::optional<std::string> validate_field_value(
        ParsedField const& field, ConstraintValue const& value,
        CollectionTypes types = CollectionTypes::NamedEnums) const {
        if (field.cmeta_kind == CMETA_DATA_UINT && field.bit_width > 0 && field.bit_width < 64) {
            if (!std::holds_alternative<NilValue>(value)) {
                uint64_t const max_val = (uint64_t{1} << field.bit_width) - 1u;
                if (auto const* iv = std::get_if<int64_t>(&value)) {
                    if (*iv < 0 || static_cast<uint64_t>(*iv) > max_val) {
                        return "Integer value out of range for uint" + std::to_string(field.bit_width);
                    }
                    return std::nullopt;
                }
                if (auto const* uv = std::get_if<uint64_t>(&value)) {
                    if (*uv > max_val) {
                        return "Integer value out of range for uint" + std::to_string(field.bit_width);
                    }
                    return std::nullopt;
                }
                return type_mismatch(value, "uint" + std::to_string(field.bit_width));
            }
        }
        if (field.cmeta_kind == CMETA_DATA_SINT && field.bit_width > 0 && field.bit_width < 64) {
            if (auto const* iv = std::get_if<int64_t>(&value)) {
                int64_t const min_val = -(int64_t{1} << (field.bit_width - 1));
                int64_t const max_val = (int64_t{1} << (field.bit_width - 1)) - 1;
                if (*iv < min_val || *iv > max_val) {
                    return "Integer value out of range for int" + std::to_string(field.bit_width);
                }
            }
        }
        if (!validate_field_type(value, field.type))
            return type_mismatch(value, field_type_name(field.type));
        if (field.type_params.empty()) return std::nullopt;
        if (field.type == FT_Enum) return validate_named_enum(value, field.type_params.front().custom_type);
        return validate_collection(value, field.type, field.type_params, types);
    }

    std::optional<std::string> validate_named_enum(ConstraintValue const& value,
                                                   std::string const& name) const {
        if (name.empty() || std::holds_alternative<NilValue>(value)) return std::nullopt;
        auto const* enumeration = std::get_if<EnumValue>(&value);
        if (!enumeration) {
            return "Type mismatch - expected enum '" + name + "', got '" + get_value_type_name(value) + "'";
        }
        if (enumeration->type_name != name) {
            return "Enum type mismatch - expected '" + name + "', got '" + enumeration->type_name + "'";
        }
        auto const& type = enum_declarations_.at(name)->underlying_type;
        auto const backing = parse_enum_backing_type(type).value();
        auto normalized = normalize_enum_numeric(enumeration->value, backing);
        if (!normalized)
            return "Value for enum '" + name + "' is outside backing type '" + type + "'";
        if (*normalized != enumeration->value)
            return "Value for enum '" + name + "' requires the canonical '" + type + "' representation";
        return std::nullopt;
    }

    std::optional<std::string> validate_collection_parameter(ConstraintValue const& value,
        TypeParameter const& parameter, CollectionTypes types) const {
        if (parameter.base_type == FT_Enum) return validate_named_enum(value, parameter.custom_type);
        if (types == CollectionTypes::All) {
            if (parameter.base_type == FT_Unknown) return std::nullopt;
            if (parameter.base_type == FT_Object) {
                if (parameter.custom_type.empty() || parse_field_type(parameter.custom_type) == FT_Object ||
                    std::holds_alternative<NilValue>(value)) return std::nullopt;
                return type_mismatch(value, parameter.custom_type);
            }
            if (!validate_field_type(value, parameter.base_type))
                return type_mismatch(value, field_type_name(parameter.base_type));
        }
        return validate_collection(value, parameter.base_type, parameter.arguments, types);
    }

    // Walk borrowed values against the declared type tree. Query bindings
    // check all leaves. Fact admission also uses this walk for named enums.
    std::optional<std::string> validate_collection(ConstraintValue const& value, FieldType kind,
        std::span<TypeParameter const> arguments, CollectionTypes types) const {
        if (arguments.empty() || std::holds_alternative<NilValue>(value)) return std::nullopt;
        auto requires_validation = [types](TypeParameter const& argument) {
            return types == CollectionTypes::All || argument.contains_named_enum();
        };

        if (kind == FT_List || kind == FT_Set) {
            auto const& element = arguments.front();
            if (!requires_validation(element)) return std::nullopt;
            auto validate_elements = [&](auto const* container, std::string_view name) -> std::optional<std::string> {
                if (!container) return type_mismatch(value, name);
                if (!*container) return std::nullopt;
                std::size_t index = 0;
                for (auto const& item : (*container)->values) {
                    if (auto error = validate_collection_parameter(item, element, types)) {
                        return std::string(name) + " element [" + std::to_string(index) + "] - " + *error;
                    }
                    ++index;
                }
                return std::nullopt;
            };
            if (kind == FT_Set) {
                return validate_elements(std::get_if<std::shared_ptr<ValueSet>>(&value), "Set");
            }
            if (auto const* facts = std::get_if<FactList>(&value)) {
                if (facts->facts.empty()) return std::nullopt;
                if (types == CollectionTypes::NamedEnums) {
                    return "List of fact references cannot supply declared enum elements";
                }
                if (element.base_type == FT_Unknown) return std::nullopt;
                if (element.base_type != FT_Object)
                    return "List of fact references cannot supply elements of type '" +
                           field_type_name(element.base_type) + "'";
                if (element.custom_type.empty() || parse_field_type(element.custom_type) == FT_Object)
                    return std::nullopt;
                for (std::size_t i = 0; i < facts->facts.size(); ++i) {
                    auto const* fact = facts->facts[i];
                    if (!fact || fact->type != element.custom_type) {
                        return "List element [" + std::to_string(i) + "] - expected fact '" +
                               element.custom_type + "', got '" + (fact ? fact->type : "nil") + "'";
                    }
                }
                return std::nullopt;
            }
            return validate_elements(std::get_if<std::shared_ptr<TypedList>>(&value), "List");
        }

        if (kind != FT_Map || arguments.size() != 2) return std::nullopt;
        bool const check_keys = requires_validation(arguments[0]);
        bool const check_values = requires_validation(arguments[1]);
        if (!check_keys && !check_values) return std::nullopt;
        auto const* map = std::get_if<std::shared_ptr<ValueMap>>(&value);
        if (!map) return type_mismatch(value, "Map");
        if (!*map) return std::nullopt;
        std::size_t index = 0;
        for (auto const& [key, mapped] : (*map)->entries) {
            if (check_keys) {
                if (auto error = validate_collection_parameter(key, arguments[0], types)) {
                    return "Map key [" + std::to_string(index) + "] - " + *error;
                }
            }
            if (check_values) {
                if (auto error = validate_collection_parameter(mapped, arguments[1], types)) {
                    return "Map value [" + std::to_string(index) + "] - " + *error;
                }
            }
            ++index;
        }
        return std::nullopt;
    }

    struct DeclarationResolution {
        ParsedDeclaration const* declaration = nullptr;
        std::vector<ParsedDeclaration const*> ambiguous_matches;

        bool is_ambiguous() const { return !ambiguous_matches.empty(); }
    };

    ParsedDeclaration const* find_declaration(std::string const& type_name) const {
        auto resolution = resolve_declaration(type_name);
        return resolution.is_ambiguous() ? nullptr : resolution.declaration;
    }

    ParsedField const* find_field(std::string const& type_name, std::string_view field_name) const {
        auto const* declaration = find_declaration(type_name);
        if (!declaration) return nullptr;
        auto const& fields = declaration->fields;
        auto found = std::find_if(fields.begin(), fields.end(), [&](ParsedField const& field) {
            return field.name == field_name;
        });
        return found == fields.end() ? nullptr : &*found;
    }

    DeclarationResolution resolve_declaration(std::string const& type_name) const {
        auto it = declarations_.find(type_name);
        if (it != declarations_.end()) {
            return {it->second, {}};
        }

        if (type_name.find('.') != std::string::npos) {
            return {};
        }

        auto short_it = short_name_declarations_.find(type_name);
        if (short_it == short_name_declarations_.end()) {
            return {};
        }
        if (short_it->second.size() == 1) {
            return {short_it->second.front(), {}};
        }
        return {nullptr, short_it->second};
    }

    static std::string short_type_name(std::string const& type_name) {
        size_t dot_pos = type_name.rfind('.');
        if (dot_pos == std::string::npos) {
            return type_name;
        }
        return type_name.substr(dot_pos + 1);
    }

    static std::string build_ambiguous_type_message(
        std::string const& type_name,
        std::vector<ParsedDeclaration const*> const& matches)
    {
        std::string msg = "Ambiguous fact type - matches ";
        for (size_t i = 0; i < matches.size(); ++i) {
            if (i > 0) {
                msg += ", ";
            }
            msg += "'";
            msg += matches[i]->type_name;
            msg += "'";
        }
        if (!type_name.empty()) {
            msg += " for input '";
            msg += type_name;
            msg += "'";
        }
        return msg;
    }

    /**
     * @brief O(1) type validation using single bitwise AND
     */
    static bool validate_field_type(ConstraintValue const& value, FieldType expected) {
        return std::visit([expected](auto const& v) -> bool {
            using T = std::decay_t<decltype(v)>;

            if constexpr (std::is_same_v<T, std::string>) {
                return (FT_STRING_COMPAT & expected) != 0;
            } else if constexpr (std::is_same_v<T, int64_t>) {
                return (FT_INT_COMPAT & expected) != 0;
            } else if constexpr (std::is_same_v<T, double>) {
                return (FT_DOUBLE_COMPAT & expected) != 0;
            } else if constexpr (std::is_same_v<T, bool>) {
                return expected == FT_Boolean;
            } else if constexpr (std::is_same_v<T, uint64_t>) {
                return expected == FT_UInt64;
            } else if constexpr (std::is_same_v<T, BytesValue>) {
                return expected == FT_Bytes;
            } else if constexpr (std::is_same_v<T, EnumValue>) {
                return expected == FT_Enum;
            } else if constexpr (std::is_same_v<T, DateTimeValue>) {
                return expected == FT_DateTime;
            } else if constexpr (std::is_same_v<T, DateValue>) {
                return expected == FT_Date;
            } else if constexpr (std::is_same_v<T, TimeValue>) {
                return expected == FT_Time;
            } else if constexpr (std::is_same_v<T, DurationValue>) {
                return expected == FT_Duration;
            } else if constexpr (std::is_same_v<T, DecimalValue>) {
                return expected == FT_Decimal;
            } else if constexpr (std::is_same_v<T, BigIntValue>) {
                return expected == FT_BigInt;
            } else if constexpr (std::is_same_v<T, MoneyValue>) {
                return expected == FT_Money;
            } else if constexpr (std::is_same_v<T, UuidValue>) {
                return (FT_UUID_COMPAT & expected) != 0;
            } else if constexpr (std::is_same_v<T, NilValue>) {
                return true;  // Nil is valid for any type
            } else if constexpr (std::is_same_v<T, FactList>) {
                return (FT_LIST_COMPAT & expected) != 0;
            } else if constexpr (std::is_same_v<T, std::shared_ptr<TypedList>>) {
                return (FT_LIST_COMPAT & expected) != 0;
            } else if constexpr (std::is_same_v<T, std::shared_ptr<ValueSet>>) {
                return (FT_SET_COMPAT & expected) != 0;
            } else if constexpr (std::is_same_v<T, std::shared_ptr<ValueMap>>) {
                return (FT_MAP_COMPAT & expected) != 0 || expected == FT_Object;
            } else {
                return false;
            }
        }, value);
    }

    static std::string get_value_type_name(ConstraintValue const& value) {
        return std::visit([](auto const& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::string>) return "String";
            else if constexpr (std::is_same_v<T, int64_t>) return "int";
            else if constexpr (std::is_same_v<T, double>) return "double";
            else if constexpr (std::is_same_v<T, bool>) return "boolean";
            else if constexpr (std::is_same_v<T, uint64_t>) return "uint64";
            else if constexpr (std::is_same_v<T, BytesValue>) return "bytes";
            else if constexpr (std::is_same_v<T, EnumValue>) return "enum";
            else if constexpr (std::is_same_v<T, DateTimeValue>) return "datetime";
            else if constexpr (std::is_same_v<T, DateValue>) return "date";
            else if constexpr (std::is_same_v<T, TimeValue>) return "time";
            else if constexpr (std::is_same_v<T, DurationValue>) return "duration";
            else if constexpr (std::is_same_v<T, DecimalValue>) return "decimal";
            else if constexpr (std::is_same_v<T, BigIntValue>) return "bigint";
            else if constexpr (std::is_same_v<T, MoneyValue>) return "money";
            else if constexpr (std::is_same_v<T, UuidValue>) return "uuid";
            else if constexpr (std::is_same_v<T, NilValue>) return "nil";
            else if constexpr (std::is_same_v<T, FactList>) return "List";
            else if constexpr (std::is_same_v<T, std::shared_ptr<TypedList>>) return "List";
            else if constexpr (std::is_same_v<T, std::shared_ptr<ValueSet>>) return "Set";
            else if constexpr (std::is_same_v<T, std::shared_ptr<ValueMap>>) return "Map";
            else return "unknown";
        }, value);
    }

    static std::string field_type_name(FieldType t) {
        switch (t) {
            case FT_String: return "String";
            case FT_Int: return "int";
            case FT_Long: return "long";
            case FT_Double: return "double";
            case FT_Float: return "float";
            case FT_Number: return "Number";
            case FT_Boolean: return "boolean";
            case FT_List: return "List";
            case FT_Set: return "Set";
            case FT_Map: return "Map";
            case FT_Uuid: return "uuid";
            case FT_UInt64: return "uint64";
            case FT_Bytes: return "bytes";
            case FT_Enum: return "enum";
            case FT_DateTime: return "datetime";
            case FT_Date: return "date";
            case FT_Time: return "time";
            case FT_Duration: return "duration";
            case FT_Decimal: return "decimal";
            case FT_BigInt: return "bigint";
            case FT_Money: return "money";
            case FT_Object: return "Object";
            default: return "unknown";
        }
    }

    std::map<std::string, ParsedDeclaration const*> declarations_;
    std::map<std::string, std::vector<ParsedDeclaration const*>> short_name_declarations_;
    // Borrowed from the same immutable knowledge base as declarations_.
    std::map<std::string_view, ParsedEnum const*> enum_declarations_;
};

#endif // SCHEMA_VALIDATOR_HPP
