#ifndef RETE_MIR_PLAN_HPP
#define RETE_MIR_PLAN_HPP

#include "model/constraint_types.hpp"
#include "model/fact.hpp"
#include "model/token.hpp"
#include "rete/compiler/lhs_access_plan.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct CompiledNetwork;
class ReteNode;
class TerminalNode;
class StatefulSession;
enum class PropagationType;

namespace rulesforge {

class ExpressionDescriptor;

enum class ReteMirStatus : int64_t {
    False = 0,
    True = 1,
    HostRequest = 2,
    FlushHits = 3,
};

enum class ReteSlotKind : int64_t {
    Missing = 0,
    Int64 = 1,
    UInt64 = 2,
    Double = 3,
    Bool = 4,
    String = 5,
    Other = 6,
};

enum class ReteHostRequest : int64_t {
    EvalArithRhs = 0,
    MatchCompiledRegex = 1,
    MatchDynamicRegex = 2,
};

// Standard-layout flat field slot directly addressable from MIR native code:
//   offset 0:  kind    (MIR_T_I64)
//   offset 8:  payload (MIR_T_I64 for i64/u64/bool/strlen, MIR_T_D for double)
//   offset 16: raw     (MIR_T_P -> ConstraintValue const*, zero-copy borrow)
struct FactSlot {
    int64_t kind = 0;
    int64_t payload = 0;
    void const* raw = nullptr;
};
static_assert(sizeof(FactSlot) == 24);
static_assert(std::is_standard_layout_v<FactSlot>);

struct FactTypeLayout {
    std::string type_name;
    uint32_t type_id = 0;
    // Interned, alphabetically sorted simple field names matching InternedKeyMap order.
    std::vector<std::string_view> fields;

    int32_t find_slot(std::string_view field) const noexcept {
        auto it = std::lower_bound(fields.begin(), fields.end(), field);
        if (it != fields.end() && *it == field) {
            return static_cast<int32_t>(it - fields.begin());
        }
        return -1;
    }
};

inline void pack_fact_slot(ConstraintValue const* value, FactSlot& out) noexcept {
    out.raw = value;
    if (auto const* v = std::get_if<int64_t>(value)) {
        out.kind = static_cast<int64_t>(ReteSlotKind::Int64);
        out.payload = *v;
    } else if (auto const* v = std::get_if<uint64_t>(value)) {
        out.kind = static_cast<int64_t>(ReteSlotKind::UInt64);
        out.payload = std::bit_cast<int64_t>(*v);
    } else if (auto const* v = std::get_if<double>(value)) {
        out.kind = static_cast<int64_t>(ReteSlotKind::Double);
        out.payload = std::bit_cast<int64_t>(*v);
    } else if (auto const* v = std::get_if<bool>(value)) {
        out.kind = static_cast<int64_t>(ReteSlotKind::Bool);
        out.payload = *v ? 1 : 0;
    } else if (auto const* v = std::get_if<std::string>(value)) {
        out.kind = static_cast<int64_t>(ReteSlotKind::String);
        out.payload = static_cast<int64_t>(v->size());
    } else {
        out.kind = static_cast<int64_t>(ReteSlotKind::Other);
        out.payload = 0;
    }
}

// Per-session bump-allocated flat slot store (zero per-fact malloc).
class FactSlotStore {
public:
    static constexpr int64_t kDirectIdLimit = 1 << 20;
    static constexpr std::size_t kSlabSlots = 4096;

    FactSlot const* find(Fact const* fact) const noexcept {
        if (!fact) return nullptr;
        int64_t const id = fact->id;
        if (id > 0 && id < kDirectIdLimit) {
            auto const idx = static_cast<std::size_t>(id);
            if (idx < slots_by_id_.size() && slots_by_id_[idx].owner == fact) {
                return slots_by_id_[idx].ptr;
            }
        }
        if (auto it = slots_by_ptr_.find(fact); it != slots_by_ptr_.end()) return it->second.ptr;
        auto temporary = temporary_slots_.find(fact);
        return temporary == temporary_slots_.end() ? nullptr : temporary->second.data();
    }

    FactSlot const* sync(Fact const& fact, FactTypeLayout const& layout, bool& has_fact_list) {
        std::size_t const field_count = layout.fields.size();
        FactSlot* dest = get_or_alloc(fact, field_count);
        pack(fact, layout, dest, has_fact_list);
        return dest;
    }

    void sync_temporary(Fact const& fact, FactTypeLayout const& layout) {
        auto& slots = temporary_slots_[&fact];
        slots.resize(layout.fields.size());
        bool has_fact_list;
        pack(fact, layout, slots.data(), has_fact_list);
    }

    void erase_temporary(Fact const* fact) noexcept { temporary_slots_.erase(fact); }

private:
    static void pack(Fact const& fact, FactTypeLayout const& layout, FactSlot* dest, bool& has_fact_list) {
        auto it = fact.fields.begin();
        auto const end = fact.fields.end();
        has_fact_list = false;

        for (std::size_t s = 0; s < layout.fields.size(); ++s) {
            std::string_view const target = layout.fields[s];
            if (it != end && it->first.data() == target.data()) {
                if (std::holds_alternative<FactList>(it->second)) has_fact_list = true;
                pack_fact_slot(&it->second, dest[s]);
                ++it;
                continue;
            }
            while (it != end && it->first < target) {
                if (std::holds_alternative<FactList>(it->second)) has_fact_list = true;
                ++it;
            }
            if (it != end && (it->first.data() == target.data() || it->first == target)) {
                if (std::holds_alternative<FactList>(it->second)) has_fact_list = true;
                pack_fact_slot(&it->second, dest[s]);
                ++it;
            } else {
                dest[s].kind = 0;
                dest[s].payload = 0;
                dest[s].raw = nullptr;
            }
        }
        while (it != end) {
            if (std::holds_alternative<FactList>(it->second)) has_fact_list = true;
            ++it;
        }
    }

public:
    void erase(Fact const* fact) noexcept {
        if (!fact) return;
        int64_t const id = fact->id;
        if (id > 0 && id < kDirectIdLimit) {
            auto const idx = static_cast<std::size_t>(id);
            if (idx < slots_by_id_.size() && slots_by_id_[idx].owner == fact) {
                slots_by_id_[idx] = {};
                return;
            }
        }
        if (!slots_by_ptr_.empty()) {
            slots_by_ptr_.erase(fact);
        }
    }

private:
    struct SlotEntry {
        Fact const* owner = nullptr;
        FactSlot* ptr = nullptr;
        std::size_t cap = 0;
    };

    FactSlot* alloc_slots(std::size_t count) {
        if (count == 0) {
            return &empty_sentinel_;
        }
        if (cur_slab_ != nullptr && cur_used_ + count <= cur_cap_) {
            FactSlot* result = cur_slab_ + cur_used_;
            cur_used_ += count;
            return result;
        }
        std::size_t next_cap = cur_cap_ == 0 ? 256 : std::min<std::size_t>(cur_cap_ * 4, kSlabSlots);
        if (count > next_cap) {
            next_cap = count;
        }
        slabs_.push_back(std::make_unique_for_overwrite<FactSlot[]>(next_cap));
        cur_slab_ = slabs_.back().get();
        cur_cap_ = next_cap;
        cur_used_ = count;
        return cur_slab_;
    }

    FactSlot* get_or_alloc(Fact const& fact, std::size_t count) {
        int64_t const id = fact.id;
        if (id > 0 && id < kDirectIdLimit) {
            auto const idx = static_cast<std::size_t>(id);
            if (idx >= slots_by_id_.size()) {
                slots_by_id_.resize(std::max(idx + 1, slots_by_id_.size() * 2 + 64));
            }
            SlotEntry& entry = slots_by_id_[idx];
            if (entry.owner == &fact) {
                if (entry.cap < count) {
                    entry.ptr = alloc_slots(count);
                    entry.cap = count;
                }
                return entry.ptr;
            }
            if (entry.owner == nullptr) {
                entry.owner = &fact;
                entry.ptr = alloc_slots(count);
                entry.cap = count;
                return entry.ptr;
            }
            // Different Fact* reusing an already-occupied numeric ID: keep both isolated via pointer map.
        }
        SlotEntry& entry = slots_by_ptr_[&fact];
        if (!entry.ptr || entry.cap < count) {
            entry.owner = &fact;
            entry.ptr = alloc_slots(count);
            entry.cap = count;
        }
        return entry.ptr;
    }

    FactSlot empty_sentinel_{};
    std::vector<std::unique_ptr<FactSlot[]>> slabs_;
    FactSlot* cur_slab_ = nullptr;
    std::size_t cur_used_ = 0;
    std::size_t cur_cap_ = 0;
    std::vector<SlotEntry> slots_by_id_;
    std::unordered_map<Fact const*, SlotEntry> slots_by_ptr_;
    std::unordered_map<Fact const*, std::vector<FactSlot>> temporary_slots_;
};

// Flat bitset replacing std::unordered_set<int64_t> for AlphaExit passing state.
struct FlatFactBitset {
    static constexpr int64_t kDirectLimit = 1 << 20;

    std::vector<uint64_t> words;
    std::unordered_set<int64_t> overflow;

    bool test(int64_t id) const noexcept {
        if (id >= 0 && id < kDirectLimit) {
            std::size_t const word = static_cast<std::size_t>(id) >> 6;
            if (word >= words.size()) return false;
            return ((words[word] >> (static_cast<unsigned>(id) & 63u)) & 1ULL) != 0;
        }
        return overflow.find(id) != overflow.end();
    }

    void set(int64_t id) {
        if (id >= 0 && id < kDirectLimit) {
            std::size_t const word = static_cast<std::size_t>(id) >> 6;
            if (word >= words.size()) words.resize(word + 1, 0);
            words[word] |= (1ULL << (static_cast<unsigned>(id) & 63u));
            return;
        }
        overflow.insert(id);
    }

    bool test_and_clear(int64_t id) noexcept {
        if (id >= 0 && id < kDirectLimit) {
            std::size_t const word = static_cast<std::size_t>(id) >> 6;
            if (word >= words.size()) return false;
            uint64_t const mask = 1ULL << (static_cast<unsigned>(id) & 63u);
            bool const had = (words[word] & mask) != 0;
            words[word] &= ~mask;
            return had;
        }
        return overflow.erase(id) > 0;
    }
};

struct ReteMirFrame {
    void const* fact = nullptr;
    FactSlot const* fact_slots = nullptr;
    void const* token = nullptr;
    FactSlotStore const* slot_store = nullptr;
    void* scratch = nullptr;
    int64_t continuation = 0;
    int64_t request_kind = 0;
    int64_t request_index = 0;
    int64_t flag = 0;
    int64_t cached_q = 0;
    FactSlot lhs{};
    FactSlot rhs{};
};
static_assert(std::is_standard_layout_v<ReteMirFrame>);

using ReteMirEntry = int64_t (*)(ReteMirFrame*);

struct ReteRouterFrame {
    FactSlot const* const* fact_slots = nullptr;
    Fact const* const* facts = nullptr;
    int64_t* out_hits = nullptr;
    void* scratch = nullptr;
    int64_t fact_count = 0;
    int64_t cur_index = 0;
    int64_t hit_count = 0;
    int64_t hit_capacity = 0;
    int64_t continuation = 0;
    int64_t request_kind = 0;
    int64_t request_index = 0;
    int64_t flag = 0;
    int64_t cached_q = 0;
    FactSlot lhs{};
    FactSlot rhs{};
};
static_assert(std::is_standard_layout_v<ReteRouterFrame>);

using ReteRouterEntry = int64_t (*)(ReteRouterFrame*);

struct ReteCompiledRegex {
    std::regex pattern;
    bool negate = false;
};

struct AlphaExit {
    int32_t exit_slot = -1;
    std::vector<TerminalNode*> direct_terminals;
    std::vector<ReteNode*> beta_children;
};

struct CompiledAlphaRouter {
    ReteRouterEntry entry = nullptr;
    FactTypeLayout const* layout = nullptr;
    bool needs_host_driver = false;
    bool uses_scratch = false;
    std::vector<AlphaExit> exits;

    // Pointer-stable tables referenced by fused MIR router code.
    std::deque<std::vector<PathSegment>> owned_paths;
    std::deque<ConstraintValue> owned_literals;
    std::deque<std::vector<ConstraintValue>> owned_value_lists;
    std::deque<ReteCompiledRegex> compiled_regexes;
    std::vector<LhsExpressionPlan> arith_exprs;
};

struct RetePredicateProgram {
    ReteMirEntry entry = nullptr;
    bool needs_host_driver = false;
    bool uses_scratch = false;

    // Pointer-stable tables referenced by compiled MIR machine code.
    std::deque<std::vector<PathSegment>> owned_paths;
    std::deque<ConstraintValue> owned_literals;
    std::deque<std::vector<ConstraintValue>> owned_value_lists;
    std::deque<ReteCompiledRegex> compiled_regexes;
    std::vector<LhsExpressionPlan> arith_exprs;

};

class ReteMirPlan {
public:
    ReteMirPlan(ReteMirPlan const&) = delete;
    ReteMirPlan& operator=(ReteMirPlan const&) = delete;
    ReteMirPlan(ReteMirPlan&&) = delete;
    ReteMirPlan& operator=(ReteMirPlan&&) = delete;
    ~ReteMirPlan();

    static std::unique_ptr<ReteMirPlan> compile(CompiledNetwork& network);

private:
    struct MirState;

    ReteMirPlan();
    static void build_fact_layouts(CompiledNetwork& network);

    std::unique_ptr<MirState> mir_state_;
};

void dispatch_alpha_router_single(CompiledAlphaRouter const& router,
                                  StatefulSession& session,
                                  Fact* fact,
                                  FactSlot const* slots,
                                  PropagationType p_type,
                                  bool deferred);

void dispatch_alpha_router_batch(CompiledAlphaRouter const& router,
                                 StatefulSession& session,
                                 std::vector<Fact*>& facts,
                                 std::vector<FactSlot const*> const& fact_slots,
                                 PropagationType p_type,
                                 bool deferred);

bool execute_rete_predicate_with_host(RetePredicateProgram const& program,
                                      Fact const& fact,
                                      FactSlot const* fact_slots,
                                      Token const* token,
                                      FactSlotStore const* slot_store);

bool execute_rete_predicate_with_scratch(RetePredicateProgram const& program,
                                         Fact const& fact,
                                         FactSlot const* fact_slots,
                                         Token const* token,
                                         FactSlotStore const* slot_store);

inline bool execute_rete_predicate(RetePredicateProgram const& program,
                                   Fact const& fact,
                                   FactSlot const* fact_slots,
                                   Token const* token,
                                   FactSlotStore const* slot_store) {
    if (!program.entry || program.needs_host_driver) {
        return execute_rete_predicate_with_host(program, fact, fact_slots, token, slot_store);
    }
    if (program.uses_scratch) {
        return execute_rete_predicate_with_scratch(program, fact, fact_slots, token, slot_store);
    }
    ReteMirFrame frame{};
    frame.fact = &fact;
    frame.fact_slots = fact_slots;
    frame.token = token;
    frame.slot_store = slot_store;
    return program.entry(&frame) != 0;
}

} // namespace rulesforge

#endif // RETE_MIR_PLAN_HPP
