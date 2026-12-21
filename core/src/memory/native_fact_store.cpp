#include "memory/native_fact_store.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

namespace rulesforge {
namespace {

constexpr size_t align_up(size_t value, size_t alignment) noexcept {
  if (alignment <= 1) return value;
  return (value + alignment - 1) & ~(alignment - 1);
}

size_t safe_pool_alignment(size_t desired) noexcept {
  size_t const max_align = object_pool_max_alignment();
  size_t align = std::max(desired, alignof(Fact));
  // Ensure power of two
  size_t p2 = 1;
  while (p2 < align && p2 < max_align) p2 <<= 1;
  return std::min(p2, max_align);
}

// Synthesized string and bytes slots are views. Keep their backing bytes in one
// allocation whose lifetime follows the fact (or the replay/result snapshot).
size_t buffer_size(TypeDescriptor const &desc, void const *source) {
  if (!source || desc.is_external_cmeta) return 0;
  size_t total = 0;
  for (auto const &field : desc.fields) {
    if (!field.is_synthesized_string && !field.is_synthesized_bytes) continue;
    auto const *ptr = static_cast<uint8_t const *>(source) + field.byte_offset;
    auto measure = [&](auto slot) {
      std::memcpy(&slot, ptr, sizeof(slot));
      if (slot.size && !slot.data) throw std::invalid_argument("Missing data for " + field.name);
      if (slot.size > std::numeric_limits<size_t>::max() - total) {
        throw std::invalid_argument("Native buffer size overflow");
      }
      total += slot.size;
    };
    if (field.is_synthesized_string) measure(NativeStringSlot{});
    else measure(NativeBytesSlot{});
  }
  return total;
}

void copy_trivial(TypeDescriptor const &desc, void *target, void const *source,
                  std::vector<uint8_t> &buffers) {
  std::memmove(target, source, desc.payload_size);
  if (desc.is_external_cmeta) return;
  size_t offset = 0;
  for (auto const &field : desc.fields) {
    if (!field.is_synthesized_string && !field.is_synthesized_bytes) continue;
    auto *ptr = static_cast<uint8_t *>(target) + field.byte_offset;
    auto copy = [&](auto slot) {
      std::memcpy(&slot, ptr, sizeof(slot));
      if (slot.size) {
        auto *data = buffers.data() + offset;
        std::memcpy(data, slot.data, slot.size);
        slot.data = reinterpret_cast<decltype(slot.data)>(data);
        offset += slot.size;
      } else {
        slot.data = nullptr;
      }
      std::memcpy(ptr, &slot, sizeof(slot));
    };
    if (field.is_synthesized_string) copy(NativeStringSlot{});
    else copy(NativeBytesSlot{});
  }
}

void init_cmeta(TypeDescriptor const &desc, void *target, void const *source) {
  if (cmeta_data_value_init_zero(desc.cmeta_desc, target) != CMETA_OK) {
    throw std::runtime_error("Failed to initialize CMeta native fact '" + desc.name + "'");
  }
  if (source && cmeta_data_value_copy(desc.cmeta_desc, target, source) != CMETA_OK) {
    (void)cmeta_data_value_restore_zero(desc.cmeta_desc, target);
    throw std::runtime_error("Failed to copy CMeta native fact '" + desc.name + "'");
  }
}

} // namespace

std::shared_ptr<void> snapshot_native_payload(TypeDescriptor const &desc, void const *source) {
  auto const alignment = std::align_val_t(std::max(desc.payload_align, alignof(std::max_align_t)));
  std::vector<uint8_t> buffers(buffer_size(desc, source));
  void *payload = ::operator new(desc.payload_size, alignment);
  try {
    if (desc.has_trivial_lifecycle) copy_trivial(desc, payload, source, buffers);
    else init_cmeta(desc, payload, source);
  } catch (...) {
    ::operator delete(payload, alignment);
    throw;
  }
  auto *cleanup = desc.has_trivial_lifecycle ? nullptr : desc.cmeta_desc;
  return {payload, [alignment, cleanup, buffers = std::move(buffers)](void *ptr) {
    if (cleanup) (void)cmeta_data_value_restore_zero(cleanup, ptr);
    ::operator delete(ptr, alignment);
  }};
}

void *StringArena::alloc_raw(size_t len, size_t align, size_t &total_bytes_used,
                             size_t &peak_bytes_used, size_t hard_limit) {
  if (len == 0) return nullptr;
  if (!blocks_.empty()) {
    auto &blk = blocks_.back();
    size_t const aligned_used = align_up(blk.used, align);
    if (aligned_used <= blk.capacity && len <= blk.capacity - aligned_used) {
      void *ptr = blk.data.get() + aligned_used;
      blk.used = aligned_used + len;
      return ptr;
    }
  }
  size_t const block_cap = std::max(kDefaultBlockSize, len + align);
  if (hard_limit != std::numeric_limits<size_t>::max()) {
    if (block_cap > hard_limit || total_bytes_used > hard_limit - block_cap) {
      throw ResourceLimitException("Session memory quota exceeded allocating string arena block");
    }
  }
  Block blk;
  blk.data = std::make_unique<uint8_t[]>(block_cap);
  blk.capacity = block_cap;
  blk.used = len;
  void *ptr = blk.data.get();
  blocks_.push_back(std::move(blk));
  bytes_allocated_ += block_cap;
  total_bytes_used += block_cap;
  if (total_bytes_used > peak_bytes_used) peak_bytes_used = total_bytes_used;
  return ptr;
}

char const *StringArena::alloc_string(std::string_view text, size_t &total_bytes_used,
                                      size_t &peak_bytes_used, size_t hard_limit) {
  if (text.empty()) return "";
  auto *buf = static_cast<char *>(
      alloc_raw(text.size() + 1, 1, total_bytes_used, peak_bytes_used, hard_limit));
  std::memcpy(buf, text.data(), text.size());
  buf[text.size()] = '\0';
  return buf;
}

uint8_t const *StringArena::alloc_bytes(uint8_t const *data, size_t len,
                                        size_t &total_bytes_used,
                                        size_t &peak_bytes_used, size_t hard_limit) {
  if (!data || len == 0) return nullptr;
  auto *buf = static_cast<uint8_t *>(
      alloc_raw(len, 1, total_bytes_used, peak_bytes_used, hard_limit));
  std::memcpy(buf, data, len);
  return buf;
}

void StringArena::reset() {
  blocks_.clear();
  bytes_allocated_ = 0;
}

NativeFactStore::NativeFactStore(size_t max_memory_bytes)
    : max_memory_bytes_(max_memory_bytes), string_arena_(max_memory_bytes) {
  live_facts_.reserve(64);
}

NativeFactStore::~NativeFactStore() { reset(); }

void NativeFactStore::check_quota(size_t additional_bytes) const {
  if (max_memory_bytes_ == 0) return;
  if (additional_bytes > max_memory_bytes_ ||
      bytes_used_ > max_memory_bytes_ - additional_bytes) {
    throw ResourceLimitException("Session fact store memory quota (" +
                                 std::to_string(max_memory_bytes_) + " bytes) exceeded");
  }
}

void NativeFactStore::record_alloc(size_t bytes) {
  bytes_used_ += bytes;
  if (bytes_used_ > peak_bytes_used_) {
    peak_bytes_used_ = bytes_used_;
  }
}

void NativeFactStore::record_free(size_t bytes) {
  bytes_used_ = (bytes <= bytes_used_) ? (bytes_used_ - bytes) : 0;
}

NativeFactStore::TypePool &NativeFactStore::get_or_create_pool(TypeDescriptor const &desc) {
  auto it = pools_.find(desc.type_id);
  if (it != pools_.end()) return it->second;

  TypePool tp;
  tp.type_id = desc.type_id;
  tp.payload_size = desc.payload_size > 0 ? desc.payload_size : 1;
  tp.slot_align = safe_pool_alignment(desc.payload_align);
  tp.payload_offset = align_up(sizeof(Fact), std::max<size_t>(desc.payload_align, 1));
  tp.slot_stride = align_up(tp.payload_offset + tp.payload_size, tp.slot_align);
  if (tp.slot_stride < sizeof(void *)) tp.slot_stride = sizeof(void *);

  object_pool_config_t cfg{};
  cfg.object_size = tp.slot_stride;
  cfg.initial_capacity = 32;
  cfg.max_capacity = 0; // Unlimited pool growth; hard quota enforced by NativeFactStore::check_quota
  cfg.zero_on_alloc = false;

  tp.pool = object_pool_create_aligned(&cfg, tp.slot_align);
  if (!tp.pool) {
    throw std::bad_alloc();
  }
  auto [inserted, _] = pools_.emplace(desc.type_id, std::move(tp));
  return inserted->second;
}

NativeFactStore::TypePool &NativeFactStore::get_or_create_generic_pool() {
  if (generic_pool_.pool) return generic_pool_;
  generic_pool_.type_id = 0;
  generic_pool_.payload_offset = sizeof(Fact);
  generic_pool_.payload_size = 0;
  generic_pool_.slot_align = safe_pool_alignment(alignof(Fact));
  generic_pool_.slot_stride = align_up(sizeof(Fact), generic_pool_.slot_align);

  object_pool_config_t cfg{};
  cfg.object_size = generic_pool_.slot_stride;
  cfg.initial_capacity = 32;
  cfg.max_capacity = 0;
  cfg.zero_on_alloc = false;

  generic_pool_.pool = object_pool_create_aligned(&cfg, generic_pool_.slot_align);
  if (!generic_pool_.pool) {
    throw std::bad_alloc();
  }
  return generic_pool_;
}

Fact *NativeFactStore::create_native_fact(TypeDescriptor const &desc,
                                          void const *native_data,
                                          size_t native_size) {
  if (native_data != nullptr && native_size != desc.payload_size) {
    throw std::invalid_argument("Native fact size mismatch for type '" + desc.name +
                                "': expected " + std::to_string(desc.payload_size) +
                                " bytes, got " + std::to_string(native_size));
  }

  TypePool &tp = get_or_create_pool(desc);
  size_t const bytes = buffer_size(desc, native_data);
  if (bytes > std::numeric_limits<size_t>::max() - tp.slot_stride) {
    throw ResourceLimitException("Native fact size overflow");
  }
  size_t const cost = tp.slot_stride + bytes;
  check_quota(cost);
  std::vector<uint8_t> buffers(bytes);

  void *raw = object_pool_alloc(tp.pool);
  if (!raw) throw std::bad_alloc();

  auto *fact = new (raw) Fact();
  void *payload = static_cast<uint8_t *>(raw) + tp.payload_offset;
  fact->type_id = desc.type_id;
  fact->type_desc = &desc;
  fact->type = desc.name;
  fact->native_payload = payload;
  fact->native_payload_size = desc.payload_size;
  fact->present_mask = (native_data != nullptr) ? ~uint64_t{0} : uint64_t{0};
  fact->flags = FACT_FLAG_NATIVE_BACKED | FACT_FLAG_STORE_OWNED |
                (desc.is_external_cmeta ? FACT_FLAG_EXTERNAL_CMETA : FACT_FLAG_NONE);

  try {
    if (desc.has_trivial_lifecycle) {
      if (native_data != nullptr && desc.payload_size > 0) {
        copy_trivial(desc, payload, native_data, buffers);
      } else if (desc.payload_size > 0) {
        std::memset(payload, 0, desc.payload_size);
      }
    } else {
      init_cmeta(desc, payload, native_data);
    }
  } catch (...) {
    fact->~Fact();
    object_pool_free(tp.pool, raw);
    throw;
  }

  live_index_[fact] = live_facts_.size();
  live_facts_.push_back({fact, desc.type_id, cost, std::move(buffers)});
  record_alloc(cost);
  return fact;
}

void NativeFactStore::update_native_payload(Fact &fact, void const *native_data,
                                            size_t native_size) {
  if (!fact.is_native_backed() || !native_data) {
    throw std::invalid_argument("update_native_payload requires a native-backed fact and data");
  }
  auto const &desc = *fact.type_desc;
  if (native_size != desc.payload_size) {
    throw std::invalid_argument("Native fact update size mismatch for type '" + desc.name + "'");
  }
  if (desc.has_trivial_lifecycle) {
    auto &entry = live_facts_[live_index_.at(&fact)];
    size_t const old_size = entry.buffers.size();
    size_t const bytes = buffer_size(desc, native_data);
    if (bytes > old_size) check_quota(bytes - old_size);
    std::vector<uint8_t> buffers(bytes);
    copy_trivial(desc, fact.native_payload, native_data, buffers);
    entry.buffers = std::move(buffers);
    entry.accounted_bytes = entry.accounted_bytes - old_size + bytes;
    record_free(old_size);
    record_alloc(bytes);
  } else {
    cmeta_status st = cmeta_data_value_restore_zero(desc.cmeta_desc, fact.native_payload);
    if (st != CMETA_OK) {
      throw std::runtime_error("Failed to reset CMeta native fact before update");
    }
    st = cmeta_data_value_copy(desc.cmeta_desc, fact.native_payload, native_data);
    if (st != CMETA_OK) {
      (void)cmeta_data_value_restore_zero(desc.cmeta_desc, fact.native_payload);
      throw std::runtime_error("Failed to copy updated CMeta native fact");
    }
  }
  // Clear cached fields map so reads observe the freshly updated native payload.
  fact.present_mask = ~uint64_t{0};
  fact.fields.clear();
}

Fact *NativeFactStore::create_fact(TypeDescriptor const *desc) {
  if (desc != nullptr) {
    return create_native_fact(*desc, nullptr, 0);
  }
  TypePool &gp = get_or_create_generic_pool();
  check_quota(gp.slot_stride);

  void *raw = object_pool_alloc(gp.pool);
  if (!raw) throw std::bad_alloc();

  auto *fact = new (raw) Fact();
  fact->flags = FACT_FLAG_STORE_OWNED;

  live_index_[fact] = live_facts_.size();
  live_facts_.push_back({fact, 0, gp.slot_stride, {}});
  record_alloc(gp.slot_stride);
  return fact;
}

Fact *NativeFactStore::clone_fact(Fact const &other) {
  Fact *cloned = nullptr;
  if (other.is_native_backed()) {
    cloned = create_native_fact(*other.type_desc, other.native_payload, other.native_payload_size);
    cloned->id = other.id;
    cloned->event_time_ms = other.event_time_ms;
    cloned->present_mask = other.present_mask;
    if (!other.fields.empty()) {
      cloned->fields = other.fields;
    }
  } else {
    cloned = create_fact(other.type_desc);
    cloned->id = other.id;
    cloned->type = other.type;
    cloned->event_time_ms = other.event_time_ms;
    cloned->fields = other.fields;
    if (cloned->is_native_backed()) {
      sync_fields_to_native(*cloned);
    }
  }
  return cloned;
}

void NativeFactStore::sync_fields_to_native(Fact &fact) {
  if (!fact.is_native_backed()) return;
  auto const &desc = *fact.type_desc;
  for (auto const &field : desc.fields) {
    if (!field.is_native_inline) continue;
    auto it = fact.fields.find(field.name);
    if (it == fact.fields.end()) continue;
    if (field.is_synthesized_string) {
      if (auto const *s = std::get_if<std::string>(&it->second)) {
        NativeStringSlot slot{};
        if (!s->empty()) {
          slot.data = string_arena_.alloc_string(*s, bytes_used_, peak_bytes_used_,
                                                 max_memory_bytes_);
          slot.size = s->size();
        }
        std::memcpy(static_cast<uint8_t *>(fact.native_payload) + field.byte_offset, &slot,
                    sizeof(slot));
        fact.mark_field_present(field.index);
        continue;
      }
    } else if (field.is_synthesized_bytes) {
      if (auto const *b = std::get_if<BytesValue>(&it->second)) {
        NativeBytesSlot slot{};
        if (!b->bytes.empty()) {
          slot.data = string_arena_.alloc_bytes(b->bytes.data(), b->bytes.size(), bytes_used_,
                                                peak_bytes_used_, max_memory_bytes_);
          slot.size = b->bytes.size();
        }
        std::memcpy(static_cast<uint8_t *>(fact.native_payload) + field.byte_offset, &slot,
                    sizeof(slot));
        fact.mark_field_present(field.index);
        continue;
      }
    }
    if (TypeCatalog::write_field(field, fact.native_payload, it->second, &string_arena_)) {
      fact.mark_field_present(field.index);
    }
  }
}

void NativeFactStore::destroy_fact_storage(LiveEntry const &entry) {
  Fact *fact = entry.fact;
  if (!fact) return;
  if (fact->is_native_backed() && !fact->type_desc->has_trivial_lifecycle &&
      fact->type_desc->cmeta_desc) {
    (void)cmeta_data_value_restore_zero(fact->type_desc->cmeta_desc, fact->native_payload);
  }
  fact->~Fact();
  if (entry.pool_type_id == 0) {
    if (generic_pool_.pool) object_pool_free(generic_pool_.pool, fact);
  } else {
    auto it = pools_.find(entry.pool_type_id);
    if (it != pools_.end() && it->second.pool) {
      object_pool_free(it->second.pool, fact);
    }
  }
}

void NativeFactStore::release_fact(Fact *fact) {
  if (!fact || !fact->is_store_owned()) return;
  auto it = live_index_.find(fact);
  if (it == live_index_.end()) return;

  size_t const idx = it->second;
  LiveEntry const entry = std::move(live_facts_[idx]);
  live_index_.erase(it);

  size_t const last_idx = live_facts_.size() - 1;
  if (idx != last_idx) {
    live_facts_[idx] = std::move(live_facts_[last_idx]);
    live_index_[live_facts_[idx].fact] = idx;
  }
  live_facts_.pop_back();

  destroy_fact_storage(entry);
  record_free(entry.accounted_bytes);
}

void NativeFactStore::reset() {
  for (auto const &entry : live_facts_) {
    destroy_fact_storage(entry);
  }
  live_facts_.clear();
  live_index_.clear();
  pools_.clear();
  if (generic_pool_.pool) {
    object_pool_destroy(generic_pool_.pool);
    generic_pool_.pool = nullptr;
  }
  string_arena_.reset();
  bytes_used_ = 0;
}

} // namespace rulesforge
