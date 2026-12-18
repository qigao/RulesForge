#include "model/type_catalog.hpp"
#include "memory/native_fact_store.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace rulesforge {
namespace {

constexpr size_t align_up_checked(size_t value, size_t alignment) {
  if (alignment <= 1) return value;
  size_t const rem = value % alignment;
  if (rem == 0) return value;
  size_t const pad = alignment - rem;
  if (value > std::numeric_limits<size_t>::max() - pad) {
    throw std::overflow_error("TypeCatalog layout offset overflow");
  }
  return value + pad;
}

// --- NativeStringSlot CMeta v2 buffer provider ---
bool native_str_is_zero(void const *object) {
  if (!object) return false;
  auto const *slot = static_cast<NativeStringSlot const *>(object);
  return slot->data == nullptr && slot->size == 0;
}

cmeta_status native_str_init_zero(void *object) {
  if (!object) return CMETA_INVALID_ARGUMENT;
  auto *slot = static_cast<NativeStringSlot *>(object);
  slot->data = nullptr;
  slot->size = 0;
  return CMETA_OK;
}

void native_str_restore_zero(void *object) {
  if (!object) return;
  auto *slot = static_cast<NativeStringSlot *>(object);
  slot->data = nullptr;
  slot->size = 0;
}

void native_str_move(void *destination, void *source) {
  if (!destination || !source) return;
  auto *dst = static_cast<NativeStringSlot *>(destination);
  auto *src = static_cast<NativeStringSlot *>(source);
  *dst = *src;
  src->data = nullptr;
  src->size = 0;
}

cmeta_status native_str_assign(void *object, unsigned char const *data,
                               size_t size, size_t max_bytes) {
  if (!object || (size > 0 && !data)) return CMETA_INVALID_ARGUMENT;
  if (size > max_bytes) return CMETA_CAPACITY_EXCEEDED;
  auto *slot = static_cast<NativeStringSlot *>(object);
  slot->data = reinterpret_cast<char const *>(data);
  slot->size = size;
  return CMETA_OK;
}

cmeta_status native_str_read(void const *object, unsigned char const **out_data,
                             size_t *out_size) {
  if (!object || !out_data || !out_size) return CMETA_INVALID_ARGUMENT;
  auto const *slot = static_cast<NativeStringSlot const *>(object);
  *out_data = reinterpret_cast<unsigned char const *>(slot->data);
  *out_size = slot->size;
  return CMETA_OK;
}

bool native_bytes_is_zero(void const *object) {
  if (!object) return false;
  auto const *slot = static_cast<NativeBytesSlot const *>(object);
  return slot->data == nullptr && slot->size == 0;
}

cmeta_status native_bytes_init_zero(void *object) {
  if (!object) return CMETA_INVALID_ARGUMENT;
  auto *slot = static_cast<NativeBytesSlot *>(object);
  slot->data = nullptr;
  slot->size = 0;
  return CMETA_OK;
}

void native_bytes_restore_zero(void *object) {
  if (!object) return;
  auto *slot = static_cast<NativeBytesSlot *>(object);
  slot->data = nullptr;
  slot->size = 0;
}

void native_bytes_move(void *destination, void *source) {
  if (!destination || !source) return;
  auto *dst = static_cast<NativeBytesSlot *>(destination);
  auto *src = static_cast<NativeBytesSlot *>(source);
  *dst = *src;
  src->data = nullptr;
  src->size = 0;
}

cmeta_status native_bytes_assign(void *object, unsigned char const *data,
                                 size_t size, size_t max_bytes) {
  if (!object || (size > 0 && !data)) return CMETA_INVALID_ARGUMENT;
  if (size > max_bytes) return CMETA_CAPACITY_EXCEEDED;
  auto *slot = static_cast<NativeBytesSlot *>(object);
  slot->data = data;
  slot->size = size;
  return CMETA_OK;
}

cmeta_status native_bytes_read(void const *object, unsigned char const **out_data,
                               size_t *out_size) {
  if (!object || !out_data || !out_size) return CMETA_INVALID_ARGUMENT;
  auto const *slot = static_cast<NativeBytesSlot const *>(object);
  *out_data = slot->data;
  *out_size = slot->size;
  return CMETA_OK;
}

static const cmeta_type_identity kNativeStringId =
    CMETA_TYPE_ID_ATOM_INIT("rulesforge.native_string_slot");
static const cmeta_type_desc kNativeStringType = {
    "rulesforge_string_view", sizeof(NativeStringSlot), alignof(NativeStringSlot),
    CMETA_T_OBJECT, nullptr, nullptr, &kNativeStringId};
static const cmeta_data_buffer_shape kNativeStringShape = {CMETA_DATA_BUFFER_BORROWED};
static const cmeta_data_buffer_ops kNativeStringBufOps = {
    sizeof(cmeta_data_buffer_ops), CMETA_DATA_BUFFER_OPS_ABI_VERSION,
    &kNativeStringType, CMETA_DATA_BUFFER_BORROWED,
    native_str_is_zero, native_str_assign, native_str_restore_zero,
    native_str_read, native_str_init_zero, native_str_move};
static const cmeta_data_construct_ops kNativeStringConstructOps = {
    sizeof(cmeta_data_construct_ops), CMETA_DATA_CONSTRUCT_OPS_ABI_VERSION,
    &kNativeStringType, native_str_init_zero, native_str_restore_zero,
    native_str_move,
    static_cast<cmeta_lifecycle_flags>(CMETA_LIFECYCLE_INIT_NOFAIL |
                                       CMETA_LIFECYCLE_TRIVIAL_ZERO |
                                       CMETA_LIFECYCLE_TRIVIAL_CLEANUP |
                                       CMETA_LIFECYCLE_MOVABLE)};
static const cmeta_data_desc kNativeStringDesc = {
    sizeof(cmeta_data_desc), CMETA_DATA_DESC_ABI_VERSION,
    "rulesforge.string", "String", CMETA_DATA_STRING,
    &kNativeStringType, &kNativeStringShape, &kNativeStringBufOps,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    &kNativeStringConstructOps};

static const cmeta_type_identity kNativeBytesId =
    CMETA_TYPE_ID_ATOM_INIT("rulesforge.native_bytes_slot");
static const cmeta_type_desc kNativeBytesType = {
    "rulesforge_bytes_view", sizeof(NativeBytesSlot), alignof(NativeBytesSlot),
    CMETA_T_OBJECT, nullptr, nullptr, &kNativeBytesId};
static const cmeta_data_buffer_shape kNativeBytesShape = {CMETA_DATA_BUFFER_BORROWED};
static const cmeta_data_buffer_ops kNativeBytesBufOps = {
    sizeof(cmeta_data_buffer_ops), CMETA_DATA_BUFFER_OPS_ABI_VERSION,
    &kNativeBytesType, CMETA_DATA_BUFFER_BORROWED,
    native_bytes_is_zero, native_bytes_assign, native_bytes_restore_zero,
    native_bytes_read, native_bytes_init_zero, native_bytes_move};
static const cmeta_data_construct_ops kNativeBytesConstructOps = {
    sizeof(cmeta_data_construct_ops), CMETA_DATA_CONSTRUCT_OPS_ABI_VERSION,
    &kNativeBytesType, native_bytes_init_zero, native_bytes_restore_zero,
    native_bytes_move,
    static_cast<cmeta_lifecycle_flags>(CMETA_LIFECYCLE_INIT_NOFAIL |
                                       CMETA_LIFECYCLE_TRIVIAL_ZERO |
                                       CMETA_LIFECYCLE_TRIVIAL_CLEANUP |
                                       CMETA_LIFECYCLE_MOVABLE)};
static const cmeta_data_desc kNativeBytesDesc = {
    sizeof(cmeta_data_desc), CMETA_DATA_DESC_ABI_VERSION,
    "rulesforge.bytes", "bytes", CMETA_DATA_BYTES,
    &kNativeBytesType, &kNativeBytesShape, &kNativeBytesBufOps,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    &kNativeBytesConstructOps};

#define DEFINE_CUSTOM_DESC(sym_, id_, display_, storage_t_, kind_)                   \
  static const cmeta_type_identity sym_##_id = CMETA_TYPE_ID_ATOM_INIT(id_);         \
  static const cmeta_type_desc sym_##_type = {                                       \
      display_, sizeof(storage_t_), alignof(storage_t_), CMETA_T_OBJECT,             \
      nullptr, nullptr, &sym_##_id};                                                 \
  static const cmeta_data_desc sym_##_desc = {                                       \
      sizeof(cmeta_data_desc), CMETA_DATA_DESC_ABI_VERSION, id_, display_,           \
      kind_, &sym_##_type, nullptr, nullptr, nullptr, nullptr, nullptr,              \
      nullptr, nullptr, nullptr, nullptr}

DEFINE_CUSTOM_DESC(kUuid, "rulesforge.uuid", "uuid", UuidValue, CMETA_DATA_CUSTOM);
DEFINE_CUSTOM_DESC(kDateTime, "rulesforge.datetime", "datetime", DateTimeValue, CMETA_DATA_CUSTOM);
DEFINE_CUSTOM_DESC(kDate, "rulesforge.date", "date", DateValue, CMETA_DATA_CUSTOM);
DEFINE_CUSTOM_DESC(kTime, "rulesforge.time", "time", TimeValue, CMETA_DATA_CUSTOM);
DEFINE_CUSTOM_DESC(kDuration, "rulesforge.duration", "duration", DurationValue, CMETA_DATA_CUSTOM);
DEFINE_CUSTOM_DESC(kDecimal, "rulesforge.decimal", "decimal", DecimalValue, CMETA_DATA_CUSTOM);
static const cmeta_data_desc kBigInt_desc = {
    sizeof(cmeta_data_desc), CMETA_DATA_DESC_ABI_VERSION,
    "rulesforge.bigint", "bigint", CMETA_DATA_STRING,
    &kNativeStringType, &kNativeStringShape, &kNativeStringBufOps,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    &kNativeStringConstructOps};
static const cmeta_data_desc kMoney_desc = {
    sizeof(cmeta_data_desc), CMETA_DATA_DESC_ABI_VERSION,
    "rulesforge.money", "money", CMETA_DATA_STRING,
    &kNativeStringType, &kNativeStringShape, &kNativeStringBufOps,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    &kNativeStringConstructOps};
DEFINE_CUSTOM_DESC(kNil, "rulesforge.nil", "nil", uint8_t, CMETA_DATA_CUSTOM);
DEFINE_CUSTOM_DESC(kObject, "rulesforge.object", "Object", void *, CMETA_DATA_CUSTOM);
DEFINE_CUSTOM_DESC(kSeq, "rulesforge.sequence", "List", size_t, CMETA_DATA_SEQUENCE);
DEFINE_CUSTOM_DESC(kSet, "rulesforge.set", "Set", size_t, CMETA_DATA_SET);
DEFINE_CUSTOM_DESC(kMap, "rulesforge.map", "Map", size_t, CMETA_DATA_MAP);
#undef DEFINE_CUSTOM_DESC

cmeta_data_desc const *cmeta_scalar_desc_for(cmeta_data_kind kind, uint8_t bits) noexcept {
  switch (kind) {
    case CMETA_DATA_BOOL: return &cmeta_data_bool;
    case CMETA_DATA_SINT:
      switch (bits) {
        case 8: return &cmeta_data_int8;
        case 16: return &cmeta_data_int16;
        case 32: return &cmeta_data_int32;
        case 64: default: return &cmeta_data_int64;
      }
    case CMETA_DATA_UINT:
      switch (bits) {
        case 8: return &cmeta_data_uint8;
        case 16: return &cmeta_data_uint16;
        case 32: return &cmeta_data_uint32;
        case 64: default: return &cmeta_data_uint64;
      }
    case CMETA_DATA_FLOAT:
      return bits == 32 ? &cmeta_data_float : &cmeta_data_double;
    case CMETA_DATA_STRING: return &kNativeStringDesc;
    case CMETA_DATA_BYTES: return &kNativeBytesDesc;
    default: return nullptr;
  }
}

uint8_t extract_cmeta_bits(cmeta_data_desc const *desc) noexcept {
  if (!desc) return 0;
  if (desc->kind == CMETA_DATA_SINT || desc->kind == CMETA_DATA_UINT) {
    if (desc->shape) {
      return static_cast<cmeta_data_integer_shape const *>(desc->shape)->bits;
    }
    if (desc->storage_type) return static_cast<uint8_t>(desc->storage_type->size * 8);
  } else if (desc->kind == CMETA_DATA_FLOAT) {
    if (desc->shape) {
      return static_cast<cmeta_data_float_shape const *>(desc->shape)->bits;
    }
    if (desc->storage_type) return static_cast<uint8_t>(desc->storage_type->size * 8);
  } else if (desc->kind == CMETA_DATA_BOOL) {
    return 8;
  } else if (desc->kind == CMETA_DATA_ENUM) {
    if (desc->enum_bits_ops && desc->enum_bits_ops->domain) {
      return desc->enum_bits_ops->domain->bits;
    }
    if (desc->storage_type) return static_cast<uint8_t>(desc->storage_type->size * 8);
  }
  return 0;
}

FieldType cmeta_kind_to_legacy_field_type(cmeta_data_desc const *desc) noexcept {
  if (!desc) return FT_Unknown;
  switch (desc->kind) {
    case CMETA_DATA_BOOL: return FT_Boolean;
    case CMETA_DATA_SINT:
      return extract_cmeta_bits(desc) == 64 ? FT_Long : FT_Int;
    case CMETA_DATA_UINT:
      return FT_UInt64;
    case CMETA_DATA_FLOAT:
      return extract_cmeta_bits(desc) == 32 ? FT_Float : FT_Double;
    case CMETA_DATA_STRING: return FT_String;
    case CMETA_DATA_BYTES: return FT_Bytes;
    case CMETA_DATA_ENUM: return FT_Enum;
    case CMETA_DATA_SEQUENCE: return FT_List;
    case CMETA_DATA_SET: return FT_Set;
    case CMETA_DATA_MAP: return FT_Map;
    case CMETA_DATA_STRUCT:
    case CMETA_DATA_VARIANT:
    case CMETA_DATA_CUSTOM:
    default: return FT_Object;
  }
}

bool is_cmeta_descriptor_trivial_lifecycle(cmeta_data_desc const *desc) noexcept {
  if (!desc) return false;
  if (desc->construct_ops) {
    auto const flags = cmeta_lifecycle_flags_of(desc->construct_ops);
    if ((flags & CMETA_LIFECYCLE_TRIVIAL_ZERO) && (flags & CMETA_LIFECYCLE_TRIVIAL_CLEANUP)) {
      return true;
    }
    return false;
  }
  switch (desc->kind) {
    case CMETA_DATA_BOOL:
    case CMETA_DATA_SINT:
    case CMETA_DATA_UINT:
    case CMETA_DATA_FLOAT:
      return true;
    case CMETA_DATA_ENUM:
      return desc->enum_ops == nullptr && desc->enum_bits_ops == nullptr;
    case CMETA_DATA_STRUCT: {
      if (!desc->shape) return false;
      auto const *shape = static_cast<cmeta_data_struct_shape const *>(desc->shape);
      for (size_t i = 0; i < shape->field_count; ++i) {
        if (!is_cmeta_descriptor_trivial_lifecycle(shape->fields[i].value)) {
          return false;
        }
      }
      return true;
    }
    case CMETA_DATA_BYTES:
      return desc->fixed_ops != nullptr && desc->buffer_ops != nullptr &&
             desc->buffer_ops->ownership == CMETA_DATA_BUFFER_OWNED;
    default:
      return false;
  }
}

EnumBackingType backing_from_spec(uint8_t bits, bool is_unsigned) noexcept {
  if (is_unsigned) {
    switch (bits) {
      case 8: return EnumBackingType::UInt8;
      case 16: return EnumBackingType::UInt16;
      case 32: return EnumBackingType::UInt32;
      default: return EnumBackingType::UInt64;
    }
  }
  switch (bits) {
    case 8: return EnumBackingType::Int8;
    case 16: return EnumBackingType::Int16;
    case 32: return EnumBackingType::Int32;
    default: return EnumBackingType::Int64;
  }
}

uint8_t backing_bits(EnumBackingType backing) noexcept {
  switch (backing) {
    case EnumBackingType::Int8:
    case EnumBackingType::UInt8: return 8;
    case EnumBackingType::Int16:
    case EnumBackingType::UInt16: return 16;
    case EnumBackingType::Int32:
    case EnumBackingType::UInt32: return 32;
    case EnumBackingType::Int64:
    case EnumBackingType::UInt64: return 64;
  }
  return 32;
}

bool backing_is_unsigned(EnumBackingType backing) noexcept {
  return backing == EnumBackingType::UInt8 || backing == EnumBackingType::UInt16 ||
         backing == EnumBackingType::UInt32 || backing == EnumBackingType::UInt64;
}

} // namespace

cmeta_data_desc const *native_string_slot_cmeta_desc() noexcept { return &kNativeStringDesc; }
cmeta_data_desc const *native_bytes_slot_cmeta_desc() noexcept { return &kNativeBytesDesc; }
cmeta_data_desc const *native_nil_cmeta_desc() noexcept { return &kNil_desc; }

cmeta_data_desc const *native_custom_value_cmeta_desc(FieldType ft) noexcept {
  switch (ft) {
    case FT_Uuid: return &kUuid_desc;
    case FT_DateTime: return &kDateTime_desc;
    case FT_Date: return &kDate_desc;
    case FT_Time: return &kTime_desc;
    case FT_Duration: return &kDuration_desc;
    case FT_Decimal: return &kDecimal_desc;
    case FT_BigInt: return &kBigInt_desc;
    case FT_Money: return &kMoney_desc;
    case FT_List: return &kSeq_desc;
    case FT_Set: return &kSet_desc;
    case FT_Map: return &kMap_desc;
    case FT_String: return &kNativeStringDesc;
    case FT_Bytes: return &kNativeBytesDesc;
    default: return &kObject_desc;
  }
}

std::optional<std::string_view> EnumDescriptor::find_member_name(
    EnumNumericValue const &val) const noexcept {
  for (auto const &m : members) {
    if (m.value == val) return m.name;
  }
  return std::nullopt;
}

FieldDescriptor const *TypeDescriptor::find_field(std::string_view field_name) const noexcept {
  auto it = field_index_by_name.find(std::string(field_name));
  if (it == field_index_by_name.end()) return nullptr;
  return &fields[it->second];
}

std::string TypeCatalog::short_type_name(std::string_view full_name) {
  auto const dot = full_name.rfind('.');
  return dot == std::string_view::npos ? std::string(full_name)
                                       : std::string(full_name.substr(dot + 1));
}

void TypeCatalog::index_type_name(TypeDescriptor const &desc) {
  name_to_id_[desc.name] = desc.type_id;
  if (desc.short_name != desc.name) {
    auto &vec = short_name_to_ids_[desc.short_name];
    if (std::find(vec.begin(), vec.end(), desc.type_id) == vec.end()) {
      vec.push_back(desc.type_id);
    }
  }
}

uint32_t TypeCatalog::register_cmeta_type(cmeta_data_desc const *desc) {
  if (!desc) {
    throw std::invalid_argument("register_cmeta_type: descriptor is NULL");
  }
  if (!cmeta_data_desc_valid(desc)) {
    throw std::invalid_argument("register_cmeta_type: invalid CMeta data descriptor");
  }
  if (desc->kind != CMETA_DATA_STRUCT) {
    throw std::invalid_argument("register_cmeta_type: descriptor kind must be CMETA_DATA_STRUCT");
  }
  if (!desc->storage_type || !desc->shape) {
    throw std::invalid_argument("register_cmeta_type: struct descriptor missing storage_type or shape");
  }
  std::string const type_name =
      (desc->display_name && desc->display_name[0] != '\0')
          ? std::string(desc->display_name)
          : ((desc->stable_id && desc->stable_id[0] != '\0') ? std::string(desc->stable_id)
                                                             : std::string());
  if (type_name.empty()) {
    throw std::invalid_argument("register_cmeta_type: descriptor must have a non-empty name");
  }

  // Idempotent if the exact same CMeta descriptor is registered twice.
  if (auto existing_it = name_to_id_.find(type_name); existing_it != name_to_id_.end()) {
    auto const &existing = types_[existing_it->second - 1];
    if (existing.is_external_cmeta && existing.cmeta_desc &&
        cmeta_data_desc_equal(existing.cmeta_desc, desc)) {
      return existing.type_id;
    }
    throw std::invalid_argument("register_cmeta_type: type '" + type_name +
                                "' is already registered with a different descriptor");
  }

  // Both V1 cmeta_data_struct_shape and V2 cmeta_data_reflection_shape begin with
  // cmeta_data_struct_shape at offset 0.
  auto const *struct_shape = static_cast<cmeta_data_struct_shape const *>(desc->shape);

  TypeDescriptor td;
  td.type_id = static_cast<uint32_t>(types_.size() + 1);
  td.name = type_name;
  td.short_name = short_type_name(type_name);
  td.is_external_cmeta = true;
  td.has_trivial_lifecycle = is_cmeta_descriptor_trivial_lifecycle(desc);
  td.all_fields_native = true;
  td.cmeta_desc = desc;
  td.payload_size = desc->storage_type->size;
  td.payload_align = desc->storage_type->align > 0 ? desc->storage_type->align : 1;

  td.fields.reserve(struct_shape->field_count);
  for (size_t i = 0; i < struct_shape->field_count; ++i) {
    cmeta_data_field_desc const &cf = struct_shape->fields[i];
    if (!cf.name || cf.name[0] == '\0' || !cf.value || !cf.value->storage_type) {
      throw std::invalid_argument("register_cmeta_type: invalid field descriptor in '" +
                                  type_name + "'");
    }
    if (cf.offset == CMETA_FIELD_DYNAMIC_OFFSET ||
        cf.offset > td.payload_size ||
        cf.value->storage_type->size > td.payload_size - cf.offset) {
      throw std::invalid_argument("register_cmeta_type: field '" + std::string(cf.name) +
                                  "' offset/size out of bounds in '" + type_name + "'");
    }

    FieldDescriptor fd;
    fd.name = cf.name;
    fd.index = static_cast<uint32_t>(i);
    fd.byte_offset = cf.offset;
    fd.byte_size = cf.value->storage_type->size;
    fd.alignment = cf.value->storage_type->align > 0 ? cf.value->storage_type->align : 1;
    fd.cmeta_kind = cf.value->kind;
    fd.bit_width = extract_cmeta_bits(cf.value);
    fd.legacy_type = cmeta_kind_to_legacy_field_type(cf.value);
    fd.cmeta_desc = cf.value;
    fd.is_native_inline = true;

    if (cf.value->kind == CMETA_DATA_ENUM) {
      std::string enum_name = (cf.value->display_name && cf.value->display_name[0] != '\0')
                                  ? std::string(cf.value->display_name)
                                  : (cf.value->stable_id ? std::string(cf.value->stable_id)
                                                         : (type_name + "." + fd.name + "_enum"));
      fd.enum_type_name = enum_name;
      if (cf.value->enum_bits_ops && cf.value->enum_bits_ops->domain) {
        auto const *dom = cf.value->enum_bits_ops->domain;
        fd.is_enum_unsigned = (dom->signedness == CMETA_ENUM_UNSIGNED);
        if (enum_name_to_idx_.find(enum_name) == enum_name_to_idx_.end()) {
          EnumDescriptor ed;
          ed.name = enum_name;
          ed.short_name = short_type_name(enum_name);
          ed.is_unsigned = fd.is_enum_unsigned;
          ed.bit_width = dom->bits;
          ed.backing = backing_from_spec(dom->bits, ed.is_unsigned);
          ed.cmeta_desc = cf.value;
          for (size_t k = 0; k < dom->count; ++k) {
            EnumNumericValue v = ed.is_unsigned
                                     ? EnumNumericValue{dom->items[k].bits}
                                     : EnumNumericValue{static_cast<int64_t>(dom->items[k].bits)};
            ed.members.push_back({dom->items[k].symbol ? dom->items[k].symbol : "", v});
          }
          enum_name_to_idx_[ed.name] = enums_.size();
          enums_.push_back(std::move(ed));
        }
      } else if (cf.value->shape) {
        auto const *es = static_cast<cmeta_data_enum_shape const *>(cf.value->shape);
        if (es->meta && enum_name_to_idx_.find(enum_name) == enum_name_to_idx_.end()) {
          EnumDescriptor ed;
          ed.name = enum_name;
          ed.short_name = short_type_name(enum_name);
          ed.is_unsigned = false;
          ed.bit_width = fd.bit_width > 0 ? fd.bit_width : 32;
          ed.backing = backing_from_spec(ed.bit_width, false);
          ed.cmeta_desc = cf.value;
          for (size_t k = 0; k < es->meta->count; ++k) {
            ed.members.push_back(
                {es->meta->items[k].symbol ? es->meta->items[k].symbol : "",
                 EnumNumericValue{es->meta->items[k].value}});
          }
          enum_name_to_idx_[ed.name] = enums_.size();
          enums_.push_back(std::move(ed));
        }
      }
    }

    td.field_index_by_name[fd.name] = fd.index;
    td.fields.push_back(std::move(fd));
  }

  types_.push_back(std::move(td));
  TypeDescriptor const &stored = types_.back();
  index_type_name(stored);
  external_descs_.push_back(desc);
  return stored.type_id;
}

void TypeCatalog::ensure_synthesized_enum(ParsedEnum const &parsed_enum) {
  if (enum_name_to_idx_.find(parsed_enum.enum_name) != enum_name_to_idx_.end()) {
    return;
  }
  auto const backing = parse_enum_backing_type(parsed_enum.underlying_type)
                           .value_or(EnumBackingType::Int32);
  uint8_t const bits = backing_bits(backing);
  bool const is_unsigned = backing_is_unsigned(backing);

  SynthesizedEnumMeta &meta = synthesized_enums_.emplace_back();
  meta.name = parsed_enum.enum_name;
  meta.stable_id = "rulesforge.enum." + parsed_enum.enum_name;
  meta.member_names.reserve(parsed_enum.values.size());
  meta.items.reserve(parsed_enum.values.size());
  for (auto const &m : parsed_enum.values) {
    meta.member_names.push_back(m.name);
    int64_t val = std::holds_alternative<int64_t>(m.value)
                      ? std::get<int64_t>(m.value)
                      : static_cast<int64_t>(std::get<uint64_t>(m.value));
    meta.items.push_back({val, meta.member_names.back().c_str(), meta.member_names.back().c_str()});
  }
  meta.enum_desc = {meta.name.c_str(), meta.items.empty() ? nullptr : meta.items.data(),
                    meta.items.size()};
  meta.enum_shape = {&meta.enum_desc};
  meta.identity = CMETA_TYPE_ID_ATOM_INIT(meta.stable_id.c_str());
  size_t const storage_bytes = bits / 8;
  meta.type_desc = {meta.name.c_str(), storage_bytes, storage_bytes,
                    CMETA_T_INTEGER, nullptr, nullptr, &meta.identity};
  meta.data_desc = {sizeof(cmeta_data_desc), CMETA_DATA_DESC_ABI_VERSION,
                    meta.stable_id.c_str(), meta.name.c_str(), CMETA_DATA_ENUM,
                    &meta.type_desc, &meta.enum_shape, nullptr, nullptr, nullptr,
                    nullptr, nullptr, nullptr, nullptr, nullptr};

  EnumDescriptor ed;
  ed.name = parsed_enum.enum_name;
  ed.short_name = short_type_name(parsed_enum.enum_name);
  ed.backing = backing;
  ed.is_unsigned = is_unsigned;
  ed.bit_width = bits;
  ed.cmeta_desc = &meta.data_desc;
  ed.members = parsed_enum.values;
  enum_name_to_idx_[ed.name] = enums_.size();
  enums_.push_back(std::move(ed));
}

void TypeCatalog::register_from_declarations(std::vector<ParsedDeclaration> const &declarations,
                                             std::vector<ParsedEnum> const &enums) {
  for (auto const &e : enums) {
    ensure_synthesized_enum(e);
  }

  for (auto const &decl : declarations) {
    if (decl.type_name.empty()) continue;
    if (name_to_id_.find(decl.type_name) != name_to_id_.end()) {
      continue; // Already registered (e.g. external CMeta type)
    }

    TypeDescriptor td;
    td.type_id = static_cast<uint32_t>(types_.size() + 1);
    td.name = decl.type_name;
    td.short_name = short_type_name(decl.type_name);
    td.is_external_cmeta = false;
    td.has_trivial_lifecycle = true;
    td.all_fields_native = true;

    SynthesizedMeta &meta = synthesized_meta_.emplace_back();
    meta.name = decl.type_name;
    meta.stable_id = "rulesforge.type." + decl.type_name;
    meta.field_names.reserve(decl.fields.size());
    meta.field_ids.reserve(decl.fields.size());
    meta.field_type_names.reserve(decl.fields.size());
    meta.layout_fields.reserve(decl.fields.size());
    meta.data_fields.reserve(decl.fields.size());

    size_t offset = 0;
    size_t max_align = 1;
    td.fields.reserve(decl.fields.size());

    for (size_t i = 0; i < decl.fields.size(); ++i) {
      auto const &pf = decl.fields[i];
      FieldDescriptor fd;
      fd.name = pf.name;
      fd.index = static_cast<uint32_t>(i);
      fd.legacy_type = pf.type;
      fd.cmeta_kind = pf.cmeta_kind;
      fd.bit_width = pf.bit_width;

      // Resolve exact storage descriptor for synthesized natural-aligned layout.
      cmeta_data_desc const *field_desc = nullptr;
      if (pf.type == FT_Boolean) {
        fd.cmeta_kind = CMETA_DATA_BOOL;
        fd.bit_width = 8;
        field_desc = &cmeta_data_bool;
        fd.is_native_inline = true;
      } else if (pf.type == FT_Int || pf.type == FT_Long) {
        fd.cmeta_kind = CMETA_DATA_SINT;
        if (fd.bit_width == 0) fd.bit_width = (pf.type == FT_Long) ? 64 : 64;
        // NOTE: RFL `int` declarations can hold 64-bit values in legacy rules unless
        // schema explicitly pinned a narrower width (8/16/32).
        field_desc = cmeta_scalar_desc_for(CMETA_DATA_SINT, fd.bit_width);
        fd.is_native_inline = true;
      } else if (pf.type == FT_UInt64) {
        fd.cmeta_kind = CMETA_DATA_UINT;
        if (fd.bit_width == 0) fd.bit_width = 64;
        field_desc = cmeta_scalar_desc_for(CMETA_DATA_UINT, fd.bit_width);
        fd.is_native_inline = true;
      } else if (pf.type == FT_Float || pf.type == FT_Double || pf.type == FT_Number) {
        fd.cmeta_kind = CMETA_DATA_FLOAT;
        if (fd.bit_width == 0) fd.bit_width = (pf.type == FT_Float) ? 32 : 64;
        field_desc = cmeta_scalar_desc_for(CMETA_DATA_FLOAT, fd.bit_width);
        fd.is_native_inline = true;
      } else if (pf.type == FT_String) {
        fd.cmeta_kind = CMETA_DATA_STRING;
        field_desc = &kNativeStringDesc;
        fd.is_native_inline = true;
        fd.is_synthesized_string = true;
      } else if (pf.type == FT_Bytes) {
        fd.cmeta_kind = CMETA_DATA_BYTES;
        field_desc = &kNativeBytesDesc;
        fd.is_native_inline = true;
        fd.is_synthesized_bytes = true;
      } else if (pf.type == FT_Enum) {
        fd.cmeta_kind = CMETA_DATA_ENUM;
        fd.is_synthesized_enum = true;
        if (!pf.type_params.empty()) {
          fd.enum_type_name = pf.type_params.front().custom_type;
        }
        EnumDescriptor const *ed = find_enum(fd.enum_type_name);
        if (ed) {
          fd.enum_desc = ed;
          fd.bit_width = ed->bit_width;
          fd.is_enum_unsigned = ed->is_unsigned;
          field_desc = ed->cmeta_desc;
        } else {
          fd.bit_width = 64;
          fd.is_enum_unsigned = false;
          field_desc = &cmeta_data_int64;
        }
        fd.is_native_inline = true;
      } else {
        // Extended or container types (datetime, decimal, money, uuid, list, set, map, nested object)
        field_desc = native_custom_value_cmeta_desc(pf.type);
        fd.cmeta_kind = field_desc->kind;
        fd.is_native_inline = false;
        td.all_fields_native = false;
      }

      fd.cmeta_desc = field_desc;
      fd.byte_size = (field_desc && field_desc->storage_type) ? field_desc->storage_type->size : 8;
      fd.alignment = (field_desc && field_desc->storage_type && field_desc->storage_type->align > 0)
                         ? field_desc->storage_type->align
                         : 1;
      offset = align_up_checked(offset, fd.alignment);
      fd.byte_offset = offset;
      if (offset > std::numeric_limits<size_t>::max() - fd.byte_size) {
        throw std::overflow_error("TypeCatalog field size overflow");
      }
      offset += fd.byte_size;
      if (fd.alignment > max_align) max_align = fd.alignment;

      meta.field_names.push_back(fd.name);
      meta.field_ids.push_back(meta.stable_id + "." + fd.name);
      meta.field_type_names.push_back(
          (field_desc && field_desc->display_name) ? field_desc->display_name : "unknown");
      meta.layout_fields.push_back({meta.field_names.back().c_str(),
                                    meta.field_type_names.back().c_str(),
                                    fd.byte_offset, fd.byte_size, fd.alignment,
                                    field_desc ? field_desc->storage_type : nullptr,
                                    nullptr});
      meta.data_fields.push_back({meta.field_ids.back().c_str(),
                                  meta.field_names.back().c_str(),
                                  fd.byte_offset, field_desc});

      td.field_index_by_name[fd.name] = fd.index;
      td.fields.push_back(std::move(fd));
    }

    td.payload_align = max_align;
    td.payload_size = offset == 0 ? 1 : align_up_checked(offset, max_align);

    meta.struct_desc = {meta.name.c_str(), td.payload_size, td.payload_align,
                        meta.layout_fields.empty() ? nullptr : meta.layout_fields.data(),
                        meta.layout_fields.size()};
    meta.struct_shape = {&meta.struct_desc,
                         meta.data_fields.empty() ? nullptr : meta.data_fields.data(),
                         meta.data_fields.size()};
    meta.identity = CMETA_TYPE_ID_ATOM_INIT(meta.stable_id.c_str());
    meta.type_desc = {meta.name.c_str(), td.payload_size, td.payload_align,
                      CMETA_T_OBJECT, nullptr, nullptr, &meta.identity};
    meta.data_desc = {sizeof(cmeta_data_desc), CMETA_DATA_DESC_ABI_VERSION,
                      meta.stable_id.c_str(), meta.name.c_str(), CMETA_DATA_STRUCT,
                      &meta.type_desc, &meta.struct_shape, nullptr, nullptr, nullptr,
                      nullptr, nullptr, nullptr, nullptr, nullptr};

    td.cmeta_desc = &meta.data_desc;
    types_.push_back(std::move(td));
    index_type_name(types_.back());
  }
}

void TypeCatalog::export_external_declarations(std::vector<ParsedDeclaration> &out_declarations,
                                               std::vector<ParsedEnum> &out_enums) const {
  for (auto const &ed : enums_) {
    bool exists = false;
    for (auto const &existing : out_enums) {
      if (existing.enum_name == ed.name) {
        exists = true;
        break;
      }
    }
    if (exists) continue;
    ParsedEnum pe;
    pe.enum_name = ed.name;
    switch (ed.backing) {
      case EnumBackingType::Int8: pe.underlying_type = "int8"; break;
      case EnumBackingType::UInt8: pe.underlying_type = "uint8"; break;
      case EnumBackingType::Int16: pe.underlying_type = "int16"; break;
      case EnumBackingType::UInt16: pe.underlying_type = "uint16"; break;
      case EnumBackingType::Int32: pe.underlying_type = "int32"; break;
      case EnumBackingType::UInt32: pe.underlying_type = "uint32"; break;
      case EnumBackingType::Int64: pe.underlying_type = "int64"; break;
      case EnumBackingType::UInt64: pe.underlying_type = "uint64"; break;
    }
    pe.values = ed.members;
    pe.annotations["cmeta_source"] = "native";
    out_enums.push_back(std::move(pe));
  }

  for (auto const &td : types_) {
    if (!td.is_external_cmeta) continue;
    bool exists = false;
    for (auto const &existing : out_declarations) {
      if (existing.type_name == td.name) {
        exists = true;
        break;
      }
    }
    if (exists) continue;

    ParsedDeclaration decl;
    decl.type_name = td.name;
    decl.annotations["cmeta_source"] = "native";
    decl.fields.reserve(td.fields.size());
    for (auto const &fd : td.fields) {
      ParsedField pf;
      pf.name = fd.name;
      pf.type = fd.legacy_type;
      pf.cmeta_kind = fd.cmeta_kind;
      pf.bit_width = fd.bit_width;
      if (fd.legacy_type == FT_Enum && !fd.enum_type_name.empty()) {
        pf.type_params.emplace_back(FT_Enum, fd.enum_type_name);
      }
      decl.fields.push_back(std::move(pf));
    }
    out_declarations.push_back(std::move(decl));
  }
}

void TypeCatalog::register_cmeta_function(cmeta_function_desc const *fn_desc,
                                          CmetaFunctionInvokeFn invoke,
                                          void *user_data) {
  if (!fn_desc || !invoke) {
    throw std::invalid_argument("register_cmeta_function: descriptor and invoker must be non-NULL");
  }
  if (!cmeta_function_desc_valid(fn_desc)) {
    throw std::invalid_argument("register_cmeta_function: invalid cmeta_function_desc");
  }
  if (!fn_desc->name || fn_desc->name[0] == '\0') {
    throw std::invalid_argument("register_cmeta_function: function name must be non-empty");
  }

  std::string name(fn_desc->name);
  auto it = function_name_to_idx_.find(name);
  if (it != function_name_to_idx_.end()) {
    functions_[it->second] = CmetaFunctionDescriptor{name, fn_desc, invoke, user_data};
    return;
  }
  function_name_to_idx_[name] = functions_.size();
  functions_.push_back(CmetaFunctionDescriptor{std::move(name), fn_desc, invoke, user_data});
}

TypeDescriptor const *TypeCatalog::find_by_id(uint32_t type_id) const noexcept {
  if (type_id == 0 || type_id > types_.size()) return nullptr;
  return &types_[type_id - 1];
}

TypeDescriptor const *TypeCatalog::find_by_name(std::string_view name) const noexcept {
  if (name.empty()) return nullptr;
  std::string key(name);
  if (auto it = name_to_id_.find(key); it != name_to_id_.end()) {
    return &types_[it->second - 1];
  }
  if (name.find('.') == std::string_view::npos) {
    if (auto sit = short_name_to_ids_.find(key);
        sit != short_name_to_ids_.end() && sit->second.size() == 1) {
      return &types_[sit->second.front() - 1];
    }
  }
  return nullptr;
}

EnumDescriptor const *TypeCatalog::find_enum(std::string_view name) const noexcept {
  if (name.empty()) return nullptr;
  auto it = enum_name_to_idx_.find(std::string(name));
  if (it != enum_name_to_idx_.end()) return &enums_[it->second];
  return nullptr;
}

CmetaFunctionDescriptor const *TypeCatalog::find_function(std::string_view name) const noexcept {
  if (name.empty()) return nullptr;
  auto it = function_name_to_idx_.find(std::string(name));
  if (it != function_name_to_idx_.end()) return &functions_[it->second];
  return nullptr;
}

std::vector<TypeDescriptor const *> TypeCatalog::all_types() const {
  std::vector<TypeDescriptor const *> out;
  out.reserve(types_.size());
  for (auto const &td : types_) {
    out.push_back(&td);
  }
  return out;
}

std::optional<bool> TypeCatalog::invoke_function_as_predicate(
    CmetaFunctionDescriptor const &fn,
    std::vector<ConstraintValue> const &args) const {
  if (!fn.desc || !fn.invoke) return std::nullopt;
  if (args.size() != fn.desc->param_count) return std::nullopt;

  struct MarshaledArg {
    union {
      bool b;
      int8_t i8;
      uint8_t u8;
      int16_t i16;
      uint16_t u16;
      int32_t i32;
      uint32_t u32;
      int64_t i64;
      uint64_t u64;
      float f32;
      double f64;
      char const *cstr;
    } data{};
  };

  std::vector<MarshaledArg> storage(args.size());
  std::vector<std::string> owned_strings;
  std::vector<void const *> ptrs(args.size(), nullptr);

  auto as_i64 = [](ConstraintValue const &v) -> std::optional<int64_t> {
    if (auto const *p = std::get_if<int64_t>(&v)) return *p;
    if (auto const *p = std::get_if<uint64_t>(&v)) {
      if (*p <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return static_cast<int64_t>(*p);
      }
    }
    if (auto const *p = std::get_if<double>(&v)) return static_cast<int64_t>(*p);
    if (auto const *p = std::get_if<bool>(&v)) return *p ? 1 : 0;
    return std::nullopt;
  };
  auto as_u64 = [](ConstraintValue const &v) -> std::optional<uint64_t> {
    if (auto const *p = std::get_if<uint64_t>(&v)) return *p;
    if (auto const *p = std::get_if<int64_t>(&v)) {
      if (*p >= 0) return static_cast<uint64_t>(*p);
    }
    if (auto const *p = std::get_if<bool>(&v)) return *p ? 1u : 0u;
    return std::nullopt;
  };
  auto as_f64 = [](ConstraintValue const &v) -> std::optional<double> {
    if (auto const *p = std::get_if<double>(&v)) return *p;
    if (auto const *p = std::get_if<int64_t>(&v)) return static_cast<double>(*p);
    if (auto const *p = std::get_if<uint64_t>(&v)) return static_cast<double>(*p);
    return std::nullopt;
  };

  for (size_t i = 0; i < args.size(); ++i) {
    cmeta_type_desc const *pt = fn.desc->params[i].type;
    if (!pt) return std::nullopt;
    switch (pt->kind) {
      case CMETA_T_BOOL: {
        if (auto const *p = std::get_if<bool>(&args[i])) {
          storage[i].data.b = *p;
        } else if (auto iv = as_i64(args[i])) {
          storage[i].data.b = (*iv != 0);
        } else {
          return std::nullopt;
        }
        ptrs[i] = &storage[i].data.b;
        break;
      }
      case CMETA_T_INTEGER: {
        bool const is_unsigned =
            cmeta_type_equal(pt, &cmeta_type_uint8) || cmeta_type_equal(pt, &cmeta_type_uint16) ||
            cmeta_type_equal(pt, &cmeta_type_uint32) || cmeta_type_equal(pt, &cmeta_type_uint64) ||
            cmeta_type_equal(pt, &cmeta_type_size);
        if (is_unsigned) {
          auto uv = as_u64(args[i]);
          if (!uv) return std::nullopt;
          if (pt->size == 1) { storage[i].data.u8 = static_cast<uint8_t>(*uv); ptrs[i] = &storage[i].data.u8; }
          else if (pt->size == 2) { storage[i].data.u16 = static_cast<uint16_t>(*uv); ptrs[i] = &storage[i].data.u16; }
          else if (pt->size == 4) { storage[i].data.u32 = static_cast<uint32_t>(*uv); ptrs[i] = &storage[i].data.u32; }
          else { storage[i].data.u64 = *uv; ptrs[i] = &storage[i].data.u64; }
        } else {
          auto iv = as_i64(args[i]);
          if (!iv) return std::nullopt;
          if (pt->size == 1) { storage[i].data.i8 = static_cast<int8_t>(*iv); ptrs[i] = &storage[i].data.i8; }
          else if (pt->size == 2) { storage[i].data.i16 = static_cast<int16_t>(*iv); ptrs[i] = &storage[i].data.i16; }
          else if (pt->size == 4) { storage[i].data.i32 = static_cast<int32_t>(*iv); ptrs[i] = &storage[i].data.i32; }
          else { storage[i].data.i64 = *iv; ptrs[i] = &storage[i].data.i64; }
        }
        break;
      }
      case CMETA_T_FLOAT: {
        auto fv = as_f64(args[i]);
        if (!fv) return std::nullopt;
        if (pt->size == 4) { storage[i].data.f32 = static_cast<float>(*fv); ptrs[i] = &storage[i].data.f32; }
        else { storage[i].data.f64 = *fv; ptrs[i] = &storage[i].data.f64; }
        break;
      }
      case CMETA_T_POINTER: {
        if (auto const *s = std::get_if<std::string>(&args[i])) {
          storage[i].data.cstr = s->c_str();
        } else {
          owned_strings.push_back(to_string(args[i]));
          storage[i].data.cstr = owned_strings.back().c_str();
        }
        ptrs[i] = &storage[i].data.cstr;
        break;
      }
      default:
        return std::nullopt;
    }
  }

  union {
    bool b;
    int32_t i32;
    int64_t i64;
    uint64_t u64;
    double f64;
  } out_buf{};

  int const rc = fn.invoke(fn.user_data, &out_buf, ptrs.empty() ? nullptr : ptrs.data(),
                           ptrs.size());
  if (rc != 0) return std::nullopt;

  cmeta_type_desc const *rt = fn.desc->return_type;
  if (!rt) return std::nullopt;
  if (rt->kind == CMETA_T_BOOL) return out_buf.b;
  if (rt->kind == CMETA_T_INTEGER) {
    if (rt->size == 4) return out_buf.i32 != 0;
    return out_buf.i64 != 0;
  }
  return std::nullopt;
}

std::optional<ConstraintValue> TypeCatalog::read_field(FieldDescriptor const &field,
                                                       void const *payload,
                                                       EnumDescriptor const *enum_desc) {
  if (!payload || !field.is_native_inline) return std::nullopt;
  auto const *ptr = static_cast<uint8_t const *>(payload) + field.byte_offset;

  switch (field.cmeta_kind) {
    case CMETA_DATA_BOOL: {
      bool v = false;
      std::memcpy(&v, ptr, sizeof(bool));
      return ConstraintValue{v};
    }
    case CMETA_DATA_SINT: {
      switch (field.bit_width) {
        case 8: { int8_t v; std::memcpy(&v, ptr, 1); return ConstraintValue{static_cast<int64_t>(v)}; }
        case 16: { int16_t v; std::memcpy(&v, ptr, 2); return ConstraintValue{static_cast<int64_t>(v)}; }
        case 32: { int32_t v; std::memcpy(&v, ptr, 4); return ConstraintValue{static_cast<int64_t>(v)}; }
        case 64: default: { int64_t v; std::memcpy(&v, ptr, 8); return ConstraintValue{v}; }
      }
    }
    case CMETA_DATA_UINT: {
      switch (field.bit_width) {
        case 8: { uint8_t v; std::memcpy(&v, ptr, 1); return ConstraintValue{static_cast<int64_t>(v)}; }
        case 16: { uint16_t v; std::memcpy(&v, ptr, 2); return ConstraintValue{static_cast<int64_t>(v)}; }
        case 32: { uint32_t v; std::memcpy(&v, ptr, 4); return ConstraintValue{static_cast<int64_t>(v)}; }
        case 64: default: { uint64_t v; std::memcpy(&v, ptr, 8); return ConstraintValue{v}; }
      }
    }
    case CMETA_DATA_FLOAT: {
      if (field.bit_width == 32) {
        float v;
        std::memcpy(&v, ptr, 4);
        return ConstraintValue{static_cast<double>(v)};
      }
      double v;
      std::memcpy(&v, ptr, 8);
      return ConstraintValue{v};
    }
    case CMETA_DATA_STRING: {
      if (field.is_synthesized_string) {
        NativeStringSlot slot{};
        std::memcpy(&slot, ptr, sizeof(slot));
        if (!slot.data || slot.size == 0) return ConstraintValue{std::string{}};
        return ConstraintValue{std::string(slot.data, slot.size)};
      }
      if (field.cmeta_desc && field.cmeta_desc->buffer_ops) {
        unsigned char const *data = nullptr;
        size_t len = 0;
        if (cmeta_data_buffer_read(field.cmeta_desc, ptr, std::numeric_limits<size_t>::max(),
                                   &data, &len) == CMETA_OK) {
          return ConstraintValue{
              (data && len > 0) ? std::string(reinterpret_cast<char const *>(data), len)
                                : std::string{}};
        }
      }
      return std::nullopt;
    }
    case CMETA_DATA_BYTES: {
      if (field.is_synthesized_bytes) {
        NativeBytesSlot slot{};
        std::memcpy(&slot, ptr, sizeof(slot));
        BytesValue out;
        if (slot.data && slot.size > 0) out.bytes.assign(slot.data, slot.data + slot.size);
        return ConstraintValue{std::move(out)};
      }
      if (field.cmeta_desc && field.cmeta_desc->buffer_ops) {
        unsigned char const *data = nullptr;
        size_t len = 0;
        if (cmeta_data_buffer_read(field.cmeta_desc, ptr, std::numeric_limits<size_t>::max(),
                                   &data, &len) == CMETA_OK) {
          BytesValue out;
          if (data && len > 0) out.bytes.assign(data, data + len);
          return ConstraintValue{std::move(out)};
        }
      }
      return std::nullopt;
    }
    case CMETA_DATA_ENUM: {
      EnumNumericValue num = int64_t{0};
      if (field.cmeta_desc && field.cmeta_desc->enum_bits_ops) {
        uint64_t bits = 0;
        if (cmeta_data_enum_read_bits(field.cmeta_desc, ptr, &bits) != CMETA_OK) {
          return std::nullopt;
        }
        num = field.is_enum_unsigned ? EnumNumericValue{bits}
                                     : EnumNumericValue{static_cast<int64_t>(bits)};
      } else if (field.cmeta_desc && field.cmeta_desc->enum_ops) {
        int64_t v = 0;
        if (cmeta_data_enum_read(field.cmeta_desc, ptr, &v) != CMETA_OK) {
          return std::nullopt;
        }
        num = v;
      } else {
        if (field.is_enum_unsigned && field.bit_width == 64) {
          uint64_t v = 0;
          std::memcpy(&v, ptr, 8);
          num = v;
        } else if (field.is_enum_unsigned) {
          uint64_t v = 0;
          if (field.bit_width == 8) { uint8_t t; std::memcpy(&t, ptr, 1); v = t; }
          else if (field.bit_width == 16) { uint16_t t; std::memcpy(&t, ptr, 2); v = t; }
          else { uint32_t t; std::memcpy(&t, ptr, 4); v = t; }
          num = v;
        } else {
          int64_t v = 0;
          if (field.bit_width == 8) { int8_t t; std::memcpy(&t, ptr, 1); v = t; }
          else if (field.bit_width == 16) { int16_t t; std::memcpy(&t, ptr, 2); v = t; }
          else if (field.bit_width == 32) { int32_t t; std::memcpy(&t, ptr, 4); v = t; }
          else { std::memcpy(&v, ptr, 8); }
          num = v;
        }
      }
      std::string member_name;
      EnumDescriptor const *effective_enum = enum_desc ? enum_desc : field.enum_desc;
      if (effective_enum) {
        if (auto found = effective_enum->find_member_name(num)) {
          member_name = std::string(*found);
        }
      }
      return ConstraintValue{EnumValue{field.enum_type_name, num, std::move(member_name)}};
    }
    default:
      return std::nullopt;
  }
}

bool TypeCatalog::write_field(FieldDescriptor const &field,
                              void *payload,
                              ConstraintValue const &value,
                              StringArena *arena) {
  if (!payload || !field.is_native_inline) return false;
  auto *ptr = static_cast<uint8_t *>(payload) + field.byte_offset;

  if (std::holds_alternative<NilValue>(value)) {
    if (field.cmeta_desc && !field.is_synthesized_string && !field.is_synthesized_bytes &&
        !field.is_synthesized_enum) {
      if (field.cmeta_desc->buffer_ops || field.cmeta_desc->construct_ops ||
          field.cmeta_desc->enum_ops || field.cmeta_desc->enum_bits_ops) {
        return cmeta_data_value_restore_zero(field.cmeta_desc, ptr) == CMETA_OK;
      }
    }
    std::memset(ptr, 0, field.byte_size);
    return true;
  }

  switch (field.cmeta_kind) {
    case CMETA_DATA_BOOL: {
      auto const *b = std::get_if<bool>(&value);
      if (!b) return false;
      std::memcpy(ptr, b, sizeof(bool));
      return true;
    }
    case CMETA_DATA_SINT: {
      int64_t v = 0;
      if (auto const *p = std::get_if<int64_t>(&value)) {
        v = *p;
      } else if (auto const *p = std::get_if<double>(&value)) {
        if (!std::isfinite(*p) || std::trunc(*p) != *p) return false;
        v = static_cast<int64_t>(*p);
      } else {
        return false;
      }
      switch (field.bit_width) {
        case 8: {
          if (v < std::numeric_limits<int8_t>::min() || v > std::numeric_limits<int8_t>::max()) return false;
          auto t = static_cast<int8_t>(v);
          std::memcpy(ptr, &t, 1);
          return true;
        }
        case 16: {
          if (v < std::numeric_limits<int16_t>::min() || v > std::numeric_limits<int16_t>::max()) return false;
          auto t = static_cast<int16_t>(v);
          std::memcpy(ptr, &t, 2);
          return true;
        }
        case 32: {
          if (v < std::numeric_limits<int32_t>::min() || v > std::numeric_limits<int32_t>::max()) return false;
          auto t = static_cast<int32_t>(v);
          std::memcpy(ptr, &t, 4);
          return true;
        }
        case 64: default: {
          std::memcpy(ptr, &v, 8);
          return true;
        }
      }
    }
    case CMETA_DATA_UINT: {
      uint64_t v = 0;
      if (auto const *p = std::get_if<uint64_t>(&value)) {
        v = *p;
      } else if (auto const *p = std::get_if<int64_t>(&value)) {
        if (*p < 0) return false;
        v = static_cast<uint64_t>(*p);
      } else {
        return false;
      }
      switch (field.bit_width) {
        case 8: {
          if (v > std::numeric_limits<uint8_t>::max()) return false;
          auto t = static_cast<uint8_t>(v);
          std::memcpy(ptr, &t, 1);
          return true;
        }
        case 16: {
          if (v > std::numeric_limits<uint16_t>::max()) return false;
          auto t = static_cast<uint16_t>(v);
          std::memcpy(ptr, &t, 2);
          return true;
        }
        case 32: {
          if (v > std::numeric_limits<uint32_t>::max()) return false;
          auto t = static_cast<uint32_t>(v);
          std::memcpy(ptr, &t, 4);
          return true;
        }
        case 64: default: {
          std::memcpy(ptr, &v, 8);
          return true;
        }
      }
    }
    case CMETA_DATA_FLOAT: {
      double v = 0.0;
      if (auto const *p = std::get_if<double>(&value)) v = *p;
      else if (auto const *p = std::get_if<int64_t>(&value)) v = static_cast<double>(*p);
      else if (auto const *p = std::get_if<uint64_t>(&value)) v = static_cast<double>(*p);
      else return false;
      if (field.bit_width == 32) {
        auto f = static_cast<float>(v);
        std::memcpy(ptr, &f, 4);
        return true;
      }
      std::memcpy(ptr, &v, 8);
      return true;
    }
    case CMETA_DATA_STRING: {
      auto const *s = std::get_if<std::string>(&value);
      if (!s) return false;
      if (field.is_synthesized_string) {
        NativeStringSlot slot{};
        if (!s->empty()) {
          if (arena) {
            size_t dummy_used = 0, dummy_peak = 0;
            slot.data = arena->alloc_string(*s, dummy_used, dummy_peak,
                                            std::numeric_limits<size_t>::max());
          } else {
            slot.data = s->data();
          }
          slot.size = s->size();
        }
        std::memcpy(ptr, &slot, sizeof(slot));
        return true;
      }
      if (field.cmeta_desc && field.cmeta_desc->buffer_ops) {
        (void)cmeta_data_buffer_restore_zero(field.cmeta_desc, ptr);
        return cmeta_data_buffer_assign(
                   field.cmeta_desc, ptr,
                   reinterpret_cast<unsigned char const *>(s->data()), s->size(),
                   std::numeric_limits<size_t>::max()) == CMETA_OK;
      }
      return false;
    }
    case CMETA_DATA_BYTES: {
      auto const *b = std::get_if<BytesValue>(&value);
      if (!b) return false;
      if (field.is_synthesized_bytes) {
        NativeBytesSlot slot{};
        if (!b->bytes.empty()) {
          if (arena) {
            size_t dummy_used = 0, dummy_peak = 0;
            slot.data = arena->alloc_bytes(b->bytes.data(), b->bytes.size(),
                                           dummy_used, dummy_peak,
                                           std::numeric_limits<size_t>::max());
          } else {
            slot.data = b->bytes.data();
          }
          slot.size = b->bytes.size();
        }
        std::memcpy(ptr, &slot, sizeof(slot));
        return true;
      }
      if (field.cmeta_desc && field.cmeta_desc->buffer_ops) {
        (void)cmeta_data_buffer_restore_zero(field.cmeta_desc, ptr);
        return cmeta_data_buffer_assign(field.cmeta_desc, ptr, b->bytes.data(),
                                        b->bytes.size(),
                                        std::numeric_limits<size_t>::max()) == CMETA_OK;
      }
      return false;
    }
    case CMETA_DATA_ENUM: {
      auto const *ev = std::get_if<EnumValue>(&value);
      if (!ev) return false;
      if (field.cmeta_desc && field.cmeta_desc->enum_bits_ops) {
        uint64_t bits = std::holds_alternative<uint64_t>(ev->value)
                            ? std::get<uint64_t>(ev->value)
                            : static_cast<uint64_t>(std::get<int64_t>(ev->value));
        (void)cmeta_data_enum_bits_restore_zero(field.cmeta_desc, ptr);
        return cmeta_data_enum_assign_bits(field.cmeta_desc, ptr, bits) == CMETA_OK;
      }
      if (field.cmeta_desc && field.cmeta_desc->enum_ops) {
        int64_t iv = std::holds_alternative<int64_t>(ev->value)
                         ? std::get<int64_t>(ev->value)
                         : static_cast<int64_t>(std::get<uint64_t>(ev->value));
        (void)cmeta_data_enum_restore_zero(field.cmeta_desc, ptr);
        return cmeta_data_enum_assign(field.cmeta_desc, ptr, iv) == CMETA_OK;
      }
      if (field.is_enum_unsigned && field.bit_width == 64) {
        uint64_t uv = std::holds_alternative<uint64_t>(ev->value)
                          ? std::get<uint64_t>(ev->value)
                          : static_cast<uint64_t>(std::get<int64_t>(ev->value));
        std::memcpy(ptr, &uv, 8);
        return true;
      }
      int64_t iv = std::holds_alternative<int64_t>(ev->value)
                       ? std::get<int64_t>(ev->value)
                       : static_cast<int64_t>(std::get<uint64_t>(ev->value));
      if (field.bit_width == 8) { auto t = static_cast<int8_t>(iv); std::memcpy(ptr, &t, 1); }
      else if (field.bit_width == 16) { auto t = static_cast<int16_t>(iv); std::memcpy(ptr, &t, 2); }
      else if (field.bit_width == 32) { auto t = static_cast<int32_t>(iv); std::memcpy(ptr, &t, 4); }
      else { std::memcpy(ptr, &iv, 8); }
      return true;
    }
    default:
      return false;
  }
}

void TypeCatalog::describe_constraint_value(ConstraintValue const &value,
                                            CmetaValueMaterializer &scratch,
                                            cmeta_data_desc const *&out_desc,
                                            void const *&out_data,
                                            size_t &out_size) {
  auto &slot = scratch.scalars.emplace_back();
  std::visit(
      [&](auto const &v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          slot.b = v;
          out_desc = &cmeta_data_bool;
          out_data = &slot.b;
          out_size = sizeof(bool);
        } else if constexpr (std::is_same_v<T, int64_t>) {
          slot.i64 = v;
          out_desc = &cmeta_data_int64;
          out_data = &slot.i64;
          out_size = sizeof(int64_t);
        } else if constexpr (std::is_same_v<T, uint64_t>) {
          slot.u64 = v;
          out_desc = &cmeta_data_uint64;
          out_data = &slot.u64;
          out_size = sizeof(uint64_t);
        } else if constexpr (std::is_same_v<T, double>) {
          slot.f64 = v;
          out_desc = &cmeta_data_double;
          out_data = &slot.f64;
          out_size = sizeof(double);
        } else if constexpr (std::is_same_v<T, std::string>) {
          auto &owned = scratch.strings.emplace_back(v);
          slot.str = {owned.data(), owned.size()};
          out_desc = &kNativeStringDesc;
          out_data = &slot.str;
          out_size = sizeof(NativeStringSlot);
        } else if constexpr (std::is_same_v<T, BytesValue>) {
          auto &owned = scratch.byte_buffers.emplace_back(v);
          slot.bytes = {owned.bytes.empty() ? nullptr : owned.bytes.data(), owned.bytes.size()};
          out_desc = &kNativeBytesDesc;
          out_data = &slot.bytes;
          out_size = sizeof(NativeBytesSlot);
        } else if constexpr (std::is_same_v<T, EnumValue>) {
          if (std::holds_alternative<uint64_t>(v.value)) {
            slot.u64 = std::get<uint64_t>(v.value);
            out_desc = &cmeta_data_uint64;
            out_data = &slot.u64;
            out_size = sizeof(uint64_t);
          } else {
            slot.i64 = std::get<int64_t>(v.value);
            out_desc = &cmeta_data_int64;
            out_data = &slot.i64;
            out_size = sizeof(int64_t);
          }
        } else if constexpr (std::is_same_v<T, UuidValue>) {
          slot.uuid = v;
          out_desc = &kUuid_desc;
          out_data = &slot.uuid;
          out_size = sizeof(UuidValue);
        } else if constexpr (std::is_same_v<T, DateTimeValue>) {
          slot.datetime = v;
          out_desc = &kDateTime_desc;
          out_data = &slot.datetime;
          out_size = sizeof(DateTimeValue);
        } else if constexpr (std::is_same_v<T, DateValue>) {
          slot.date = v;
          out_desc = &kDate_desc;
          out_data = &slot.date;
          out_size = sizeof(DateValue);
        } else if constexpr (std::is_same_v<T, TimeValue>) {
          slot.time = v;
          out_desc = &kTime_desc;
          out_data = &slot.time;
          out_size = sizeof(TimeValue);
        } else if constexpr (std::is_same_v<T, DurationValue>) {
          slot.duration = v;
          out_desc = &kDuration_desc;
          out_data = &slot.duration;
          out_size = sizeof(DurationValue);
        } else if constexpr (std::is_same_v<T, DecimalValue>) {
          slot.decimal = v;
          out_desc = &kDecimal_desc;
          out_data = &slot.decimal;
          out_size = sizeof(DecimalValue);
        } else if constexpr (std::is_same_v<T, BigIntValue>) {
          auto &owned = scratch.strings.emplace_back(v.digits);
          slot.str = {owned.data(), owned.size()};
          out_desc = &kBigInt_desc;
          out_data = &slot.str;
          out_size = sizeof(NativeStringSlot);
        } else if constexpr (std::is_same_v<T, MoneyValue>) {
          auto &owned = scratch.strings.emplace_back(to_string(value));
          slot.str = {owned.data(), owned.size()};
          out_desc = &kMoney_desc;
          out_data = &slot.str;
          out_size = sizeof(NativeStringSlot);
        } else if constexpr (std::is_same_v<T, std::shared_ptr<TypedList>>) {
          slot.u64 = v ? v->values.size() : 0;
          out_desc = &kSeq_desc;
          out_data = &slot.u64;
          out_size = sizeof(size_t);
        } else if constexpr (std::is_same_v<T, FactList>) {
          slot.u64 = v.facts.size();
          out_desc = &kSeq_desc;
          out_data = &slot.u64;
          out_size = sizeof(size_t);
        } else if constexpr (std::is_same_v<T, std::shared_ptr<ValueSet>>) {
          slot.u64 = v ? v->values.size() : 0;
          out_desc = &kSet_desc;
          out_data = &slot.u64;
          out_size = sizeof(size_t);
        } else if constexpr (std::is_same_v<T, std::shared_ptr<ValueMap>>) {
          slot.u64 = v ? v->entries.size() : 0;
          out_desc = &kMap_desc;
          out_data = &slot.u64;
          out_size = sizeof(size_t);
        } else {
          out_desc = &kNil_desc;
          out_data = nullptr;
          out_size = 0;
        }
      },
      value);
}

bool TypeCatalog::get_field_cmeta_view(TypeDescriptor const &type,
                                       FieldDescriptor const &field,
                                       void const *payload,
                                       cmeta_data_desc const *&out_desc,
                                       void const *&out_data,
                                       size_t &out_size) noexcept {
  if (!payload || !field.is_native_inline || !field.cmeta_desc) return false;
  if (field.byte_offset > type.payload_size ||
      field.byte_size > type.payload_size - field.byte_offset) {
    return false;
  }
  out_desc = field.cmeta_desc;
  out_data = static_cast<uint8_t const *>(payload) + field.byte_offset;
  out_size = field.byte_size;
  return true;
}

} // namespace rulesforge
