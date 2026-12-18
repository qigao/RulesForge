#ifndef RETE_MIR_PLAN_HPP
#define RETE_MIR_PLAN_HPP

#include "model/constraint_types.hpp"
#include "model/fact.hpp"
#include "model/token.hpp"
#include "model/type_catalog.hpp"
#include "rete/compiler/lhs_access_plan.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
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

enum class ReteSlotKind : int64_t {
    Missing = 0,
    Int64 = 1,
    UInt64 = 2,
    Double = 3,
    Bool = 4,
    String = 5,
    Other = 6,
};

// Flat field slot directly addressable by offset/index without map lookup:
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
    TypeDescriptor const* type_desc = nullptr;
    bool all_fields_native = false;
    // Interned, alphabetically sorted simple field names matching InternedKeyMap order.
    std::vector<std::string_view> fields;
    // Parallel native field descriptors (nullptr when field is not native-inline).
    std::vector<FieldDescriptor const*> native_fields;

    int32_t find_slot(std::string_view field) const noexcept {
        auto it = std::lower_bound(fields.begin(), fields.end(), field);
        if (it != fields.end() && *it == field) {
            return static_cast<int32_t>(it - fields.begin());
        }
        return -1;
    }

    FieldDescriptor const* native_field_at(int32_t slot) const noexcept {
        if (slot < 0 || static_cast<std::size_t>(slot) >= native_fields.size()) return nullptr;
        return native_fields[static_cast<std::size_t>(slot)];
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

struct ReteCompiledRegex {
    std::regex pattern;
    bool negate = false;
};

// --- Compiled Field & Predicate Tables (No-JIT Native Offset/Slot Evaluator) ---

enum class FieldSource : uint8_t {
    DirectSlot = 0,
    FactId = 1,
    SimpleKey = 2,
    ComplexPath = 3,
};

struct CompiledFieldRef {
    FieldSource source = FieldSource::SimpleKey;
    int16_t token_depth = -1; // -1 = current right fact; >= 0 = bound token fact
    int32_t slot_id = -1;
    FieldDescriptor const* native_field = nullptr;
    std::string_view key;
    std::vector<PathSegment> const* path = nullptr;
};

enum class InlineF64Op : uint8_t {
    PushLit = 0,
    PushVar = 1,
    Neg = 2,
    Add = 3,
    Sub = 4,
    Mul = 5,
    Div = 6,
};

struct InlineF64Insn {
    InlineF64Op op = InlineF64Op::PushLit;
    int16_t token_depth = -1;
    int32_t slot_id = -1;
    FieldDescriptor const* native_field = nullptr;
    double imm = 0.0;
};

struct CompiledInlineF64Expr {
    std::vector<InlineF64Insn> insns;
    uint32_t fallback_expr_idx = 0;
};

enum class TypedPredKind : uint8_t {
    AlwaysTrue = 0,
    AlwaysFalse = 1,
    CmpInt64Lit = 2,
    CmpUInt64Lit = 3,
    CmpDoubleLit = 4,
    CmpBoolLit = 5,
    CmpStringEqNeLit = 6,
    CmpGeneralLit = 7,
    HasFlagLit = 8,
    InInt64List = 9,
    InGeneralList = 10,
    RegexLit = 11,
    CmpBoundField = 12,
    CmpInlineF64Expr = 13,
    CmpArithExpr = 14,
    Temporal = 15,
};

struct TypedPredicate {
    TypedPredKind kind = TypedPredKind::AlwaysTrue;
    CompareOp op = CompareOp::None;
    TemporalOp temporal_op = TemporalOp::None;
    bool negated = false;
    bool negate_list = false;
    CompiledFieldRef lhs{};
    CompiledFieldRef rhs{};
    union {
        int64_t i64;
        uint64_t u64;
        double f64;
        uint32_t idx;
    } imm{0};
    ConstraintValue const* literal = nullptr;
    std::vector<ConstraintValue> const* value_list = nullptr;
    uint32_t inline_i64_offset = 0;
    uint32_t inline_i64_count = 0;
};

struct PredicateTreeOp {
    enum class Kind : uint8_t { Leaf = 0, And = 1, Or = 2 };
    Kind kind = Kind::Leaf;
    uint32_t index = 0; // predicate index for Leaf, or first_child index for And/Or
    uint32_t count = 0; // child count for And/Or
};

struct AlphaExit {
    int32_t exit_slot = -1;
    std::vector<TerminalNode*> direct_terminals;
    std::vector<ReteNode*> beta_children;
};

// Read-only O(1) open-addressing int64 -> group_idx table for Alpha equality dispatch.
struct AlphaEqTable {
    struct Entry {
        int64_t key = 0;
        uint32_t group_idx = 0;
        uint8_t occupied = 0;
    };
    int32_t slot_id = -1;
    FieldDescriptor const* native_field = nullptr;
    uint32_t mask = 0;
    std::vector<Entry> entries;

    void build(int32_t slot, std::vector<std::pair<int64_t, uint32_t>> const& items) {
        slot_id = slot;
        std::size_t cap = 8;
        while (cap < items.size() * 2) cap <<= 1;
        entries.assign(cap, Entry{});
        mask = static_cast<uint32_t>(cap - 1);
        for (auto const& [k, g] : items) {
            uint32_t idx = hash_key(k) & mask;
            while (entries[idx].occupied) {
                idx = (idx + 1) & mask;
            }
            entries[idx] = Entry{k, g, 1};
        }
    }

    int32_t find(int64_t key) const noexcept {
        if (entries.empty()) return -1;
        uint32_t idx = hash_key(key) & mask;
        while (entries[idx].occupied) {
            if (entries[idx].key == key) return static_cast<int32_t>(entries[idx].group_idx);
            idx = (idx + 1) & mask;
        }
        return -1;
    }

    static uint32_t hash_key(int64_t k) noexcept {
        uint64_t x = static_cast<uint64_t>(k);
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        return static_cast<uint32_t>(x);
    }
};

struct AlphaIntervalItem {
    int64_t lo = 0;
    int64_t hi = 0;
    uint32_t group_idx = 0;
};

struct AlphaIntervalTreeNode {
    int64_t pivot = 0;
    uint32_t item_begin = 0;
    uint32_t item_end = 0;
    int32_t left_child = -1;
    int32_t right_child = -1;
};

struct AlphaIntervalTable {
    int32_t slot_id = -1;
    FieldDescriptor const* native_field = nullptr;
    std::vector<AlphaIntervalItem> items;
    std::vector<AlphaIntervalTreeNode> nodes;
};

struct AlphaGeneralBranch {
    TypedPredicate predicate{};
    uint32_t child_group = 0;
};

struct AlphaDispatchGroup {
    int32_t direct_exit = -1;
    std::vector<AlphaEqTable> eq_tables;
    std::vector<AlphaIntervalTable> interval_tables;
    std::vector<AlphaGeneralBranch> general_branches;
};

struct CompiledAlphaRouter {
    bool compiled = false;
    FactTypeLayout const* layout = nullptr;
    std::vector<AlphaExit> exits;
    std::vector<AlphaDispatchGroup> groups;

    // Pointer-stable tables referenced by compiled predicates.
    std::deque<std::vector<PathSegment>> owned_paths;
    std::deque<ConstraintValue> owned_literals;
    std::deque<std::vector<ConstraintValue>> owned_value_lists;
    std::deque<ReteCompiledRegex> compiled_regexes;
    std::vector<LhsExpressionPlan> arith_exprs;
    std::vector<CompiledInlineF64Expr> inline_f64_exprs;
    std::vector<int64_t> inline_i64_lists;
};

struct RetePredicateProgram {
    bool compiled = false;
    bool is_flat_and = true;
    std::vector<TypedPredicate> predicates;
    std::vector<PredicateTreeOp> tree_ops;

    // Pointer-stable tables referenced by compiled predicates.
    std::deque<std::vector<PathSegment>> owned_paths;
    std::deque<ConstraintValue> owned_literals;
    std::deque<std::vector<ConstraintValue>> owned_value_lists;
    std::deque<ReteCompiledRegex> compiled_regexes;
    std::vector<LhsExpressionPlan> arith_exprs;
    std::vector<CompiledInlineF64Expr> inline_f64_exprs;
    std::vector<int64_t> inline_i64_lists;
};

class ReteMirPlan {
public:
    ReteMirPlan(ReteMirPlan const&) = delete;
    ReteMirPlan& operator=(ReteMirPlan const&) = delete;
    ReteMirPlan(ReteMirPlan&&) = delete;
    ReteMirPlan& operator=(ReteMirPlan&&) = delete;
    ~ReteMirPlan();

    static std::unique_ptr<ReteMirPlan> compile(CompiledNetwork& network,
                                                TypeCatalog const* type_catalog = nullptr);

private:
    ReteMirPlan();
    static void build_fact_layouts(CompiledNetwork& network, TypeCatalog const* type_catalog);
};

void dispatch_alpha_router_single(CompiledAlphaRouter const& router,
                                  StatefulSession& session,
                                  Fact* fact,
                                  FactSlot const* slots,
                                  PropagationType p_type);

void dispatch_alpha_router_batch(CompiledAlphaRouter const& router,
                                 StatefulSession& session,
                                 std::vector<Fact*>& facts,
                                 std::vector<FactSlot const*> const& fact_slots,
                                 PropagationType p_type);

bool execute_rete_predicate(RetePredicateProgram const& program,
                            Fact const& fact,
                            FactSlot const* fact_slots,
                            Token const* token,
                            FactSlotStore const* slot_store);

} // namespace rulesforge

#endif // RETE_MIR_PLAN_HPP
