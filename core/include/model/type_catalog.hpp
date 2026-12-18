#pragma once

#include "model/constraint_types.hpp"
#include "model/value_types.hpp"

#include <cmeta/data.h>
#include <cmeta/function.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rulesforge {

class StringArena;

struct NativeStringSlot {
  char const *data = nullptr;
  size_t size = 0;
};

struct NativeBytesSlot {
  uint8_t const *data = nullptr;
  size_t size = 0;
};

// Canonical CMeta data descriptors for RulesForge synthesized slots and extended values.
cmeta_data_desc const *native_string_slot_cmeta_desc() noexcept;
cmeta_data_desc const *native_bytes_slot_cmeta_desc() noexcept;
cmeta_data_desc const *native_custom_value_cmeta_desc(FieldType ft) noexcept;
cmeta_data_desc const *native_nil_cmeta_desc() noexcept;

struct EnumDescriptor;

struct FieldDescriptor {
  std::string name;
  uint32_t index = 0;
  size_t byte_offset = 0;
  size_t byte_size = 0;
  size_t alignment = 1;
  cmeta_data_kind cmeta_kind = CMETA_DATA_CUSTOM;
  uint8_t bit_width = 0; // 8, 16, 32, 64 for SINT/UINT/FLOAT; 8 for BOOL
  FieldType legacy_type = FT_Unknown;
  cmeta_data_desc const *cmeta_desc = nullptr;
  std::string enum_type_name;
  EnumDescriptor const *enum_desc = nullptr;
  bool is_native_inline = false;
  bool is_synthesized_string = false;
  bool is_synthesized_bytes = false;
  bool is_synthesized_enum = false;
  bool is_enum_unsigned = false;
};

struct EnumDescriptor {
  std::string name;
  std::string short_name;
  EnumBackingType backing = EnumBackingType::Int32;
  bool is_unsigned = false;
  uint8_t bit_width = 32;
  cmeta_data_desc const *cmeta_desc = nullptr;
  std::vector<ParsedEnumMember> members;

  std::optional<std::string_view> find_member_name(EnumNumericValue const &val) const noexcept;
};

struct TypeDescriptor {
  uint32_t type_id = 0; // 1-based dense ID; 0 = invalid
  std::string name;     // Canonical FQN
  std::string short_name;
  bool is_external_cmeta = false;
  bool has_trivial_lifecycle = true;
  bool all_fields_native = false;
  cmeta_data_desc const *cmeta_desc = nullptr;
  size_t payload_size = 0;
  size_t payload_align = 1;
  std::vector<FieldDescriptor> fields;
  std::unordered_map<std::string, uint32_t> field_index_by_name;

  FieldDescriptor const *find_field(std::string_view field_name) const noexcept;
};

using CmetaFunctionInvokeFn = int (*)(void *user_data, void *out_result,
                                      void const *const *args, size_t arg_count);

struct CmetaFunctionDescriptor {
  std::string name;
  cmeta_function_desc const *desc = nullptr;
  CmetaFunctionInvokeFn invoke = nullptr;
  void *user_data = nullptr;
};

// Holds materialized native buffers for dynamic/query ConstraintValues exposed via CMeta views.
struct CmetaValueMaterializer {
  union ScalarStorage {
    ScalarStorage() noexcept : u64(0) {}
    ~ScalarStorage() = default;
    bool b;
    int64_t i64;
    uint64_t u64;
    double f64;
    NativeStringSlot str;
    NativeBytesSlot bytes;
    UuidValue uuid;
    DateTimeValue datetime;
    DateValue date;
    TimeValue time;
    DurationValue duration;
    DecimalValue decimal;
  };
  std::deque<ScalarStorage> scalars;
  std::deque<std::string> strings;
  std::deque<BytesValue> byte_buffers;

  void clear() {
    scalars.clear();
    strings.clear();
    byte_buffers.clear();
  }
};

// Single source of truth for all declared/registered fact types, enums, and CMeta functions.
class TypeCatalog {
public:
  TypeCatalog() = default;
  TypeCatalog(TypeCatalog const &) = delete;
  TypeCatalog &operator=(TypeCatalog const &) = delete;
  TypeCatalog(TypeCatalog &&) = default;
  TypeCatalog &operator=(TypeCatalog &&) = default;

  // Register a host-provided CMeta struct descriptor.
  // Returns the assigned 1-based TypeId. Throws std::invalid_argument on invalid descriptor.
  uint32_t register_cmeta_type(cmeta_data_desc const *desc);

  // Synthesize TypeDescriptors for all parsed/imported declarations & enums not yet registered.
  void register_from_declarations(std::vector<ParsedDeclaration> const &declarations,
                                  std::vector<ParsedEnum> const &enums);

  // Build ParsedDeclarations and ParsedEnums representing externally registered CMeta types
  // so SemanticAnalyzer can type-check RFL rules against them without duplicate `declare` blocks.
  void export_external_declarations(std::vector<ParsedDeclaration> &out_declarations,
                                    std::vector<ParsedEnum> &out_enums) const;

  // Register a native CMeta function for direct invocation from LHS/RHS.
  void register_cmeta_function(cmeta_function_desc const *fn_desc,
                               CmetaFunctionInvokeFn invoke,
                               void *user_data);

  TypeDescriptor const *find_by_id(uint32_t type_id) const noexcept;
  TypeDescriptor const *find_by_name(std::string_view name) const noexcept;
  EnumDescriptor const *find_enum(std::string_view name) const noexcept;
  CmetaFunctionDescriptor const *find_function(std::string_view name) const noexcept;
  std::vector<TypeDescriptor const *> all_types() const;
  std::vector<cmeta_data_desc const *> const &external_cmeta_descs() const noexcept {
    return external_descs_;
  }
  std::vector<CmetaFunctionDescriptor> const &cmeta_functions() const noexcept {
    return functions_;
  }

  // Invoke a registered CMeta function using marshaled ConstraintValue arguments.
  std::optional<bool> invoke_function_as_predicate(CmetaFunctionDescriptor const &fn,
                                                   std::vector<ConstraintValue> const &args) const;

  // Field value conversion between native payload bytes and ConstraintValue.
  static std::optional<ConstraintValue> read_field(FieldDescriptor const &field,
                                                   void const *payload,
                                                   EnumDescriptor const *enum_desc = nullptr);
  static bool write_field(FieldDescriptor const &field,
                          void *payload,
                          ConstraintValue const &value,
                          StringArena *arena = nullptr);

  // Materialize any ConstraintValue into a zero-copy CMeta (desc, data, size) view.
  static void describe_constraint_value(ConstraintValue const &value,
                                        CmetaValueMaterializer &scratch,
                                        cmeta_data_desc const *&out_desc,
                                        void const *&out_data,
                                        size_t &out_size);

  // Read an exact native field pointer directly from a native payload for CMeta C ABI views.
  static bool get_field_cmeta_view(TypeDescriptor const &type,
                                   FieldDescriptor const &field,
                                   void const *payload,
                                   cmeta_data_desc const *&out_desc,
                                   void const *&out_data,
                                   size_t &out_size) noexcept;

private:
  struct SynthesizedMeta {
    std::string name;
    std::string stable_id;
    std::vector<std::string> field_names;
    std::vector<std::string> field_ids;
    std::vector<std::string> field_type_names;
    std::vector<cmeta_field_desc> layout_fields;
    std::vector<cmeta_data_field_desc> data_fields;
    cmeta_struct_desc struct_desc{};
    cmeta_data_struct_shape struct_shape{};
    cmeta_type_identity identity{};
    cmeta_type_desc type_desc{};
    cmeta_data_desc data_desc{};
  };

  struct SynthesizedEnumMeta {
    std::string name;
    std::string stable_id;
    std::vector<std::string> member_names;
    std::vector<cmeta_enum_item_desc> items;
    cmeta_enum_desc enum_desc{};
    cmeta_data_enum_shape enum_shape{};
    cmeta_type_identity identity{};
    cmeta_type_desc type_desc{};
    cmeta_data_desc data_desc{};
  };

  static std::string short_type_name(std::string_view full_name);
  void index_type_name(TypeDescriptor const &desc);
  void ensure_synthesized_enum(ParsedEnum const &parsed_enum);

  std::deque<TypeDescriptor> types_;
  std::deque<SynthesizedMeta> synthesized_meta_;
  std::deque<EnumDescriptor> enums_;
  std::deque<SynthesizedEnumMeta> synthesized_enums_;
  std::vector<cmeta_data_desc const *> external_descs_;

  std::unordered_map<std::string, uint32_t> name_to_id_;
  std::unordered_map<std::string, std::vector<uint32_t>> short_name_to_ids_;
  std::unordered_map<std::string, size_t> enum_name_to_idx_;
  std::vector<CmetaFunctionDescriptor> functions_;
  std::unordered_map<std::string, size_t> function_name_to_idx_;
};

} // namespace rulesforge
