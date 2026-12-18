#include "databind_schema_importer.hpp"

#include "data_bind.h"
#include "script/script_catalog.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace rulesforge {
namespace {

std::string copy_string(char const* text) {
  return text != nullptr ? std::string(text) : std::string();
}

std::string data_bind_error_message(DataBindStatus status, DataBindError const& error)
{
  if (error.message[0] != '\0') {
    return std::string(error.message);
  }
  char const* status_name = data_bind_status_name(status);
  return status_name != nullptr ? std::string(status_name) : std::string("unknown DataBind error");
}

FieldType schema_type_to_field_type(std::string_view type)
{
  if (type == "string") {
    return FT_String;
  }
  if (type == "bool" || type == "boolean") {
    return FT_Boolean;
  }
  if (type == "float") {
    return FT_Float;
  }
  if (type == "double") {
    return FT_Double;
  }
  if (type == "uuid") {
    return FT_Uuid;
  }
  if (type == "datetime") return FT_DateTime;
  if (type == "date") return FT_Date;
  if (type == "time") return FT_Time;
  if (type == "duration") return FT_Duration;
  if (type == "decimal") return FT_Decimal;
  if (type == "bigint") return FT_BigInt;
  if (type == "money") return FT_Money;
  if (type == "uint64" || type == "uint64_t") return FT_UInt64;
  if (type == "int64" || type == "int64_t") {
    return FT_Long;
  }
  if (type == "byte" || type == "int8" || type == "int8_t" || type == "uint8" || type == "uint8_t"
      || type == "int16" || type == "int16_t" || type == "uint16" || type == "uint16_t"
      || type == "int32" || type == "int32_t" || type == "uint32" || type == "uint32_t") {
    return FT_Int;
  }
  if (type == "bytes") return FT_Bytes;
  if (type == "array" || type == "list") {
    return FT_List;
  }
  if (type == "set") {
    return FT_Set;
  }
  if (type == "map") {
    return FT_Map;
  }
  return parse_field_type(type);
}

TypeParameter make_type_parameter(std::string const& type_name)
{
  FieldType field_type = schema_type_to_field_type(type_name);
  if (field_type == FT_Unknown || field_type == FT_Object) {
    return TypeParameter(FT_Object, type_name);
  }
  return TypeParameter(field_type);
}

TypeParameter make_type_parameter(std::string const& type_name,
                                  std::set<std::string> const& enum_names)
{
  if (enum_names.contains(type_name)) {
    return TypeParameter(FT_Enum, type_name);
  }
  return make_type_parameter(type_name);
}

ParsedField convert_field(DataBindSchemaField const& field,
                          std::set<std::string> const& enum_names)
{
  ParsedField out;
  out.name = copy_string(field.name);

  std::string type = copy_string(field.type);
  std::string collection_kind = copy_string(field.collection_kind);
  if (collection_kind.empty() && type == "array") {
    collection_kind = "list";
  }
  if (field.is_group) {
    collection_kind = "list";
  }

  if (collection_kind == "list" || collection_kind == "array") {
    out.type = FT_List;
    out.cmeta_kind = CMETA_DATA_SEQUENCE;
    std::string inner_type = copy_string(field.inner_type);
    if (!inner_type.empty()) {
      out.type_params.push_back(make_type_parameter(inner_type, enum_names));
    }
    return out;
  }
  if (collection_kind == "set") {
    out.type = FT_Set;
    out.cmeta_kind = CMETA_DATA_SET;
    std::string inner_type = copy_string(field.inner_type);
    if (!inner_type.empty()) {
      out.type_params.push_back(make_type_parameter(inner_type, enum_names));
    }
    return out;
  }
  if (collection_kind == "map") {
    out.type = FT_Map;
    out.cmeta_kind = CMETA_DATA_MAP;
    std::string key_type = copy_string(field.key_type);
    std::string value_type = copy_string(field.value_type);
    if (!key_type.empty()) {
      out.type_params.push_back(make_type_parameter(key_type, enum_names));
    }
    if (!value_type.empty()) {
      out.type_params.push_back(make_type_parameter(value_type, enum_names));
    }
    return out;
  }

  if (field.is_enum) {
    out.type = FT_Enum;
    out.cmeta_kind = CMETA_DATA_ENUM;
    if (!type.empty()) out.type_params.emplace_back(FT_Enum, type);
    return out;
  }

  auto const spec = infer_scalar_field_spec(type);
  out.type = spec.field_type;
  out.cmeta_kind = spec.cmeta_kind;
  out.bit_width = spec.bit_width;
  if (out.type == FT_Unknown || out.type == FT_Object) {
    out.type = FT_Object;
    out.cmeta_kind = CMETA_DATA_STRUCT;
    if (!type.empty()) {
      out.type_params.emplace_back(FT_Object, type);
    }
  }
  return out;
}

void append_declaration(DataBind* codec,
                        DataBindSchemaType const& type,
                        std::filesystem::path const& schema_path,
                        std::set<std::string> const& enum_names,
                        std::vector<ParsedDeclaration>& declarations)
{
  ParsedDeclaration decl;
  decl.type_name = copy_string(type.name);
  decl.annotations["schema_source"] = schema_path.string();
  decl.annotations["schema_decl_kind"] = data_bind_schema_kind_name(type.kind);

  std::size_t field_count = data_bind_schema_field_count(codec, type.name);
  decl.fields.reserve(field_count);
  for (std::size_t field_index = 0; field_index < field_count; ++field_index) {
    DataBindSchemaField field = DATA_BIND_SCHEMA_FIELD_INIT;
    if (data_bind_schema_field_at(codec, type.name, field_index, &field)) {
      decl.fields.push_back(convert_field(field, enum_names));
    }
  }

  if (!decl.type_name.empty()) {
    declarations.push_back(std::move(decl));
  }
}

bool append_enums(DataBind* codec,
                  std::filesystem::path const& schema_path,
                  std::set<std::string>& enum_names,
                  std::vector<ParsedEnum>& enums,
                  std::vector<StructuredError>& errors)
{
  std::size_t enum_count = data_bind_schema_enum_count(codec);
  for (std::size_t i = 0; i < enum_count; ++i) {
    DataBindSchemaType enum_type = DATA_BIND_SCHEMA_TYPE_INIT;
    if (!data_bind_schema_enum_at(codec, i, &enum_type) || !enum_type.name || !*enum_type.name) {
      errors.push_back({.file_name = schema_path.string(),
                        .message = "Cannot inspect DataBind enum declaration at index " +
                                   std::to_string(i)});
      return false;
    }

    ParsedEnum parsed;
    parsed.enum_name = enum_type.name;
    parsed.pos.source = schema_path.string();
    parsed.underlying_type = copy_string(enum_type.underlying_type);
    auto backing = parse_enum_backing_type(parsed.underlying_type);
    if (!backing) {
      errors.push_back({.file_name = schema_path.string(),
                        .message = "Unsupported backing type '" + parsed.underlying_type +
                                   "' for DataBind enum '" + parsed.enum_name + "'"});
      return false;
    }
    parsed.annotations["schema_source"] = schema_path.string();
    parsed.annotations["schema_decl_kind"] = data_bind_schema_kind_name(enum_type.kind);

    std::size_t item_count = data_bind_schema_enum_item_count(codec, enum_type.name);
    parsed.values.reserve(item_count);
    for (std::size_t item_index = 0; item_index < item_count; ++item_index) {
      DataBindSchemaEnumItem item = DATA_BIND_SCHEMA_ENUM_ITEM_INIT;
      if (!data_bind_schema_enum_item_at(codec, enum_type.name, item_index, &item)) {
        errors.push_back({.file_name = schema_path.string(),
                          .message = "Cannot inspect DataBind enum '" + parsed.enum_name + "' member"});
        return false;
      }
      std::string item_name = copy_string(item.name);
      auto numeric = parse_enum_numeric(item.value, *backing == EnumBackingType::UInt64);
      if (item_name.empty() || !numeric) {
        errors.push_back({.file_name = schema_path.string(),
                          .message = "Invalid member metadata for DataBind enum '" +
                                     parsed.enum_name + "' member '" + item_name + "'"});
        return false;
      }
      parsed.values.push_back({std::move(item_name), *numeric});
    }

    enum_names.insert(parsed.enum_name);
    enums.push_back(std::move(parsed));
  }
  return true;
}

bool inside_bundle(std::filesystem::path const& root, std::filesystem::path const& file) {
  auto relative = file.lexically_relative(root);
  return !relative.empty() && *relative.begin() != "..";
}

std::optional<std::filesystem::path> resolve_program_schema(ScriptCatalog const& catalog,
                                                            std::string const& name) {
  if (name.find('\0') != std::string::npos) return std::nullopt;
  auto requested = std::filesystem::path(std::u8string(name.begin(), name.end()));
  if (requested.has_root_path()) return std::nullopt;
  auto source = std::filesystem::path(std::u8string(catalog.rule_path.begin(), catalog.rule_path.end()));
  auto candidate = (source.parent_path() / requested).lexically_normal();
  if (!inside_bundle(catalog.bundle_root, candidate)) return std::nullopt;
  std::error_code error;
  candidate = std::filesystem::canonical(candidate, error);
  if (error || !inside_bundle(catalog.bundle_root, candidate) ||
      !std::filesystem::is_regular_file(candidate, error))
    return std::nullopt;
  return candidate;
}

std::optional<std::filesystem::path> resolve_schema_path(SchemaImport const& import,
                                                         std::vector<std::string> const& base_dirs,
                                                         std::string const& default_source_name)
{
  std::filesystem::path requested(import.path);
  if (requested.is_absolute()) {
    if (std::filesystem::is_regular_file(requested)) {
      return std::filesystem::weakly_canonical(requested);
    }
    return std::nullopt;
  }

  std::vector<std::filesystem::path> search_dirs;
  std::string source_name = import.source_name.empty() ? default_source_name : import.source_name;
  if (!source_name.empty()) {
    std::filesystem::path source_path(source_name);
    if (source_path.has_parent_path()) {
      search_dirs.push_back(source_path.parent_path());
    }
  }
  for (auto const& base_dir : base_dirs) {
    if (!base_dir.empty()) {
      search_dirs.emplace_back(base_dir);
    }
  }
  if (search_dirs.empty()) {
    search_dirs.emplace_back(std::filesystem::current_path());
  }

  for (auto const& dir : search_dirs) {
    std::filesystem::path candidate = dir / requested;
    if (std::filesystem::is_regular_file(candidate)) {
      return std::filesystem::weakly_canonical(candidate);
    }
  }
  return std::nullopt;
}

bool is_declaration_kind(DataBindSchemaKind kind) {
  return kind == DATA_BIND_SCHEMA_MESSAGE
      || kind == DATA_BIND_SCHEMA_COMPOSITE
      || kind == DATA_BIND_SCHEMA_GROUP
      || kind == DATA_BIND_SCHEMA_UNION;
}

bool populate_state_from_codec(std::shared_ptr<DataBind> codec,
                               std::filesystem::path const& schema_path,
                               parser_state& state,
                               std::vector<StructuredError>& errors) {
  std::set<std::string> enum_names;
  if (!append_enums(codec.get(), schema_path, enum_names, state.parsed_enums, errors))
    return false;

  std::size_t type_count = data_bind_schema_type_count(codec.get());
  for (std::size_t i = 0; i < type_count; ++i) {
    DataBindSchemaType type = DATA_BIND_SCHEMA_TYPE_INIT;
    if (data_bind_schema_type_at(codec.get(), i, &type) && is_declaration_kind(type.kind)) {
      append_declaration(codec.get(), type, schema_path, enum_names,
                         state.parsed_declarations);
    }
  }
  state.imported_data_bind_schemas.push_back(
      ImportedDataBindSchema{schema_path.string(), std::move(codec)});
  return true;
}

bool import_schema_file(std::filesystem::path const& schema_path,
                        parser_state& state,
                        std::vector<StructuredError>& errors,
                        SchemaImport const& import)
{
  DataBind* raw_codec = nullptr;
  DataBindError error = DATA_BIND_ERROR_INIT;
  DataBindStatus status = data_bind_create(schema_path.string().c_str(), &raw_codec, &error);
  std::shared_ptr<DataBind> codec(raw_codec, data_bind_free);
  if (status != DATA_BIND_OK) {
    errors.push_back({.file_name = schema_path.string(),
                      .line = error.line > 0 ? static_cast<std::size_t>(error.line) : import.line,
                      .column = error.column > 0 ? static_cast<std::size_t>(error.column) : import.column,
                      .message = "DataBind schema load failed: "
                               + data_bind_error_message(status, error)});
    return false;
  }

  return populate_state_from_codec(std::move(codec), schema_path, state, errors);
}

std::string normalize_logical_path(std::string_view raw) {
  std::string unified(raw);
  for (char& ch : unified) {
    if (ch == '\\') ch = '/';
  }
  std::filesystem::path p(unified);
  std::string norm = p.lexically_normal().generic_string();
  while (norm.size() >= 2 && norm[0] == '.' && norm[1] == '/') {
    norm.erase(0, 2);
  }
  return norm;
}

std::optional<std::string> resolve_virtual_schema_key(
    SchemaImport const& import,
    std::map<std::string, std::string> const& virtual_schemas,
    std::string const& default_source_name) {
  if (import.path.empty() || import.path.find('\0') != std::string::npos) {
    return std::nullopt;
  }
  // 1. Direct match on requested path.
  if (virtual_schemas.find(import.path) != virtual_schemas.end()) {
    return import.path;
  }
  // 2. Normalized direct match.
  std::string const norm_req = normalize_logical_path(import.path);
  if (virtual_schemas.find(norm_req) != virtual_schemas.end()) {
    return norm_req;
  }
  // 3. Relative to importing source file's logical parent directory.
  std::string const source_name = import.source_name.empty() ? default_source_name : import.source_name;
  if (!source_name.empty()) {
    std::filesystem::path const src_parent =
        std::filesystem::path(normalize_logical_path(source_name)).parent_path();
    if (!src_parent.empty()) {
      std::string const rel = normalize_logical_path((src_parent / norm_req).generic_string());
      if (virtual_schemas.find(rel) != virtual_schemas.end()) {
        return rel;
      }
    }
  }
  // 4. Match normalized keys in virtual_schemas.
  for (auto const& [k, v] : virtual_schemas) {
    (void)v;
    if (normalize_logical_path(k) == norm_req) {
      return k;
    }
  }
  return std::nullopt;
}

bool import_schema_text(std::string const& logical_name,
                        std::string const& schema_text,
                        parser_state& state,
                        std::vector<StructuredError>& errors,
                        SchemaImport const& import) {
  if (schema_text.find('\0') != std::string::npos) {
    errors.push_back({.file_name = logical_name,
                      .line = import.line,
                      .column = import.column,
                      .message = "DataBind schema contains embedded NUL byte"});
    return false;
  }
  DataBind* raw_codec = nullptr;
  DataBindError error = DATA_BIND_ERROR_INIT;
  DataBindStatus status =
      data_bind_create_from_text(schema_text.data(), schema_text.size(), &raw_codec, &error);
  std::shared_ptr<DataBind> codec(raw_codec, data_bind_free);
  if (status != DATA_BIND_OK) {
    errors.push_back({.file_name = logical_name,
                      .line = error.line > 0 ? static_cast<std::size_t>(error.line) : import.line,
                      .column = error.column > 0 ? static_cast<std::size_t>(error.column) : import.column,
                      .message = "DataBind schema load failed: "
                               + data_bind_error_message(status, error)});
    return false;
  }
  return populate_state_from_codec(std::move(codec), std::filesystem::path(logical_name), state, errors);
}

std::string unqualified_type_name(std::string const& type_name) {
  auto const dot = type_name.find_last_of('.');
  return dot == std::string::npos ? type_name : type_name.substr(dot + 1);
}

bool has_schema_source(std::map<std::string, std::string> const& annotations) {
  return annotations.find("schema_source") != annotations.end();
}

std::string declaration_display_name(ParsedDeclaration const& decl) {
  if (decl.type_name.find('.') != std::string::npos || decl.source_package.empty()) {
    return decl.type_name;
  }
  return decl.source_package + "." + decl.type_name;
}

std::string enum_display_name(ParsedEnum const& enum_decl) {
  if (enum_decl.enum_name.find('.') != std::string::npos || enum_decl.source_package.empty()) {
    return enum_decl.enum_name;
  }
  return enum_decl.source_package + "." + enum_decl.enum_name;
}

} // namespace

bool import_databind_schemas(parser_state& state,
                             std::vector<std::string> const& base_dirs,
                             std::vector<StructuredError>& errors,
                             std::string const& default_source_name)
{
  if (state.schema_imports.empty()) {
    return true;
  }

  std::set<std::filesystem::path> loaded;
  bool ok = true;
  for (auto const& import : state.schema_imports) {
    auto resolved = state.script_catalog ? resolve_program_schema(*state.script_catalog, import.path)
                                         : resolve_schema_path(import, base_dirs, default_source_name);
    if (!resolved) {
      std::string source_name = import.source_name.empty() ? default_source_name : import.source_name;
      errors.push_back({.file_name = source_name,
                        .line = import.line,
                        .column = import.column,
                        .message = "Could not resolve DataBind schema import: " + import.path});
      ok = false;
      continue;
    }

    if (!loaded.insert(*resolved).second) {
      continue;
    }
    ok = import_schema_file(*resolved, state, errors, import) && ok;
  }
  return ok;
}

bool import_databind_schemas_from_memory(parser_state& state,
                                         std::map<std::string, std::string> const& virtual_schemas,
                                         std::vector<StructuredError>& errors,
                                         std::string const& default_source_name)
{
  if (state.schema_imports.empty()) {
    return true;
  }

  std::set<std::string> loaded;
  bool ok = true;
  for (auto const& import : state.schema_imports) {
    auto resolved = resolve_virtual_schema_key(import, virtual_schemas, default_source_name);
    if (!resolved) {
      std::string source_name = import.source_name.empty() ? default_source_name : import.source_name;
      errors.push_back({.file_name = source_name,
                        .line = import.line,
                        .column = import.column,
                        .message = "Could not resolve DataBind schema import: " + import.path});
      ok = false;
      continue;
    }

    if (!loaded.insert(*resolved).second) {
      continue;
    }
    ok = import_schema_text(*resolved, virtual_schemas.at(*resolved), state, errors, import) && ok;
  }
  return ok;
}

bool validate_schema_internal_type_names(parser_state const& state,
                                         std::vector<StructuredError>& errors,
                                         std::string const& source_name)
{
  std::map<std::string, std::string> schema_types;
  for (auto const& decl : state.parsed_declarations) {
    if (has_schema_source(decl.annotations)) {
      schema_types.emplace(unqualified_type_name(decl.type_name), decl.type_name);
    }
  }
  for (auto const& enum_decl : state.parsed_enums) {
    if (has_schema_source(enum_decl.annotations)) {
      schema_types.emplace(unqualified_type_name(enum_decl.enum_name), enum_decl.enum_name);
    }
  }

  bool ok = true;
  for (auto const& decl : state.parsed_declarations) {
    if (has_schema_source(decl.annotations)) {
      continue;
    }
    auto const short_name = unqualified_type_name(decl.type_name);
    if (schema_types.find(short_name) != schema_types.end()) {
      errors.push_back({.file_name = source_name,
                        .message = "RFL declare '" + declaration_display_name(decl)
                                 + "' conflicts with DataBind schema type '"
                                 + schema_types.at(short_name)
                                 + "'. External input types must be described by .schema; "
                                   "use a different name for internal facts."});
      ok = false;
    }
  }
  for (auto const& enum_decl : state.parsed_enums) {
    if (has_schema_source(enum_decl.annotations)) {
      continue;
    }
    auto const short_name = unqualified_type_name(enum_decl.enum_name);
    if (schema_types.find(short_name) != schema_types.end()) {
      errors.push_back({.file_name = source_name,
                        .message = "RFL enum '" + enum_display_name(enum_decl)
                                 + "' conflicts with DataBind schema type '"
                                 + schema_types.at(short_name)
                                 + "'. External input types must be described by .schema; "
                                   "use a different name for internal enums."});
      ok = false;
    }
  }
  return ok;
}

} // namespace rulesforge
