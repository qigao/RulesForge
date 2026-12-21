#pragma once

#include "model/fact.hpp"
#include "model/type_catalog.hpp"

#include <memory/object_pool.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rulesforge {

class ResourceLimitException : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

// Replay and published results need independent, aligned CMeta values.
std::shared_ptr<void> snapshot_native_payload(TypeDescriptor const &desc, void const *source);

// Monotonic block arena for session-owned synthesized string/bytes payloads.
class StringArena {
public:
  static constexpr size_t kDefaultBlockSize = 64 * 1024;

  explicit StringArena(size_t max_bytes = 64 * 1024 * 1024) : max_bytes_(max_bytes) {}

  char const *alloc_string(std::string_view text, size_t &total_bytes_used,
                           size_t &peak_bytes_used, size_t hard_limit);
  uint8_t const *alloc_bytes(uint8_t const *data, size_t len, size_t &total_bytes_used,
                             size_t &peak_bytes_used, size_t hard_limit);

  void reset();
  size_t bytes_allocated() const noexcept { return bytes_allocated_; }

private:
  void *alloc_raw(size_t len, size_t align, size_t &total_bytes_used,
                  size_t &peak_bytes_used, size_t hard_limit);

  struct Block {
    std::unique_ptr<uint8_t[]> data;
    size_t capacity = 0;
    size_t used = 0;
  };
  std::vector<Block> blocks_;
  size_t max_bytes_ = 0;
  size_t bytes_allocated_ = 0;
};

// Real native slab/object-pool Fact allocator replacing the legacy FactArena.
// Allocates per-TypeId fixed-size aligned slots from salts object_pool_t,
// manages CMeta value lifecycles (init_zero / copy / restore_zero),
// and enforces a hard max_memory_bytes quota.
class NativeFactStore {
public:
  static constexpr size_t kDefaultMaxMemoryBytes = 64 * 1024 * 1024;

  explicit NativeFactStore(size_t max_memory_bytes = kDefaultMaxMemoryBytes);
  ~NativeFactStore();

  NativeFactStore(NativeFactStore const &) = delete;
  NativeFactStore &operator=(NativeFactStore const &) = delete;

  // Allocate a native-backed Fact for a registered TypeDescriptor.
  // If native_data != nullptr, validates size == desc.payload_size and copies payload
  // via memcpy (trivial) or cmeta_data_value_copy (non-trivial).
  // If native_data == nullptr, initializes payload to semantic zero.
  Fact *create_native_fact(TypeDescriptor const &desc,
                           void const *native_data = nullptr,
                           size_t native_size = 0);

  // Update an existing native-backed Fact's payload in place from external native_data.
  void update_native_payload(Fact &fact, void const *native_data, size_t native_size);

  // Allocate a Fact (native-backed if TypeDescriptor is provided, otherwise plain header).
  Fact *create_fact(TypeDescriptor const *desc = nullptr);

  // Clone an existing Fact (preserving native payload if native-backed).
  Fact *clone_fact(Fact const &other);

  // Release a single store-owned Fact back to its per-TypeId pool (running restore_zero).
  void release_fact(Fact *fact);

  // Destroy all live facts and reset all pools and string arena.
  void reset();

  // Synchronize a Fact's native payload from its fields map (or vice versa).
  void sync_fields_to_native(Fact &fact);

  StringArena &string_arena() noexcept { return string_arena_; }

  void set_max_memory_bytes(size_t limit) noexcept { max_memory_bytes_ = limit; }
  size_t memory_usage() const noexcept { return bytes_used_; }
  size_t peak_memory_usage() const noexcept { return peak_bytes_used_; }
  size_t max_size() const noexcept { return max_memory_bytes_; }
  size_t live_fact_count() const noexcept { return live_facts_.size(); }

private:
  struct TypePool {
    uint32_t type_id = 0;
    size_t payload_offset = 0;
    size_t payload_size = 0;
    size_t slot_stride = 0;
    size_t slot_align = alignof(Fact);
    object_pool_t *pool = nullptr;

    ~TypePool() {
      if (pool) {
        object_pool_destroy(pool);
        pool = nullptr;
      }
    }
    TypePool() = default;
    TypePool(TypePool const &) = delete;
    TypePool &operator=(TypePool const &) = delete;
    TypePool(TypePool &&other) noexcept
        : type_id(other.type_id), payload_offset(other.payload_offset),
          payload_size(other.payload_size), slot_stride(other.slot_stride),
          slot_align(other.slot_align), pool(other.pool) {
      other.pool = nullptr;
    }
    TypePool &operator=(TypePool &&other) noexcept {
      if (this != &other) {
        if (pool) object_pool_destroy(pool);
        type_id = other.type_id;
        payload_offset = other.payload_offset;
        payload_size = other.payload_size;
        slot_stride = other.slot_stride;
        slot_align = other.slot_align;
        pool = other.pool;
        other.pool = nullptr;
      }
      return *this;
    }
  };

  struct LiveEntry {
    Fact *fact = nullptr;
    uint32_t pool_type_id = 0; // 0 = fallback generic pool
    size_t accounted_bytes = 0;
    std::vector<uint8_t> buffers;
  };

  TypePool &get_or_create_pool(TypeDescriptor const &desc);
  TypePool &get_or_create_generic_pool();
  void check_quota(size_t additional_bytes) const;
  void record_alloc(size_t bytes);
  void record_free(size_t bytes);
  void destroy_fact_storage(LiveEntry const &entry);

  size_t max_memory_bytes_ = kDefaultMaxMemoryBytes;
  size_t bytes_used_ = 0;
  size_t peak_bytes_used_ = 0;

  StringArena string_arena_;
  std::unordered_map<uint32_t, TypePool> pools_;
  TypePool generic_pool_;
  std::vector<LiveEntry> live_facts_;
  std::unordered_map<Fact *, size_t> live_index_;
};

} // namespace rulesforge
