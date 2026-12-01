#include "rete/compiler/rete_mir_plan.hpp"

#include "diagnostics/rete_counters.hpp"
#include "expression_descriptor.hpp"
#include "rete/compiler/compiled_network.hpp"
#include "rete/detail/evaluation.hpp"
#include "runtime/stateful_session.hpp"
#include "text/rfl_strings.hpp"
#include "text/scalar_text.hpp"

#include <mir.h>
#include <mir-gen.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace rulesforge {

struct ReteMirPlan::MirState {
    MIR_context_t context = MIR_init();
    bool generator = false;

    MirState() {
        if (!context) {
            throw std::bad_alloc();
        }
    }

    ~MirState() {
        if (generator) {
            MIR_gen_finish(context);
        }
        MIR_finish(context);
    }

    MirState(MirState const&) = delete;
    MirState& operator=(MirState const&) = delete;
};

namespace {

constexpr std::size_t kMaxConstraintTreeDepth = 64;
constexpr std::size_t kMaxInlineInListSize = 16;
constexpr int64_t kRouterHitBufferCapacity = 4096;

struct ReteScratch {
    std::optional<ConstraintValue> slots[2];
};

inline ConstraintValue const& slot_to_value(void const* raw,
                                            int64_t kind,
                                            int64_t payload,
                                            ConstraintValue& temp) noexcept {
    if (raw != nullptr) {
        return *static_cast<ConstraintValue const*>(raw);
    }
    switch (static_cast<ReteSlotKind>(kind)) {
        case ReteSlotKind::Int64:
            temp = payload;
            return temp;
        case ReteSlotKind::UInt64:
            temp = std::bit_cast<uint64_t>(payload);
            return temp;
        case ReteSlotKind::Double:
            temp = std::bit_cast<double>(payload);
            return temp;
        case ReteSlotKind::Bool:
            temp = (payload != 0);
            return temp;
        default:
            temp = NilValue{};
            return temp;
    }
}

inline ConstraintValue const& fact_slot_to_value(FactSlot const& slot, ConstraintValue& temp) noexcept {
    return slot_to_value(slot.raw, slot.kind, slot.payload, temp);
}

// --- noexcept C helpers callable directly from MIR native code ---

void const* rf_rete_bound_fact(void const* token_ptr, void const* fact_ptr, int64_t depth) noexcept {
    auto const* token = static_cast<Token const*>(token_ptr);
    if (token != nullptr) {
        if (auto const* bound = token->get_fact_at_depth(static_cast<int>(depth))) {
            return bound;
        }
        if (static_cast<int>(depth) < token->get_depth()) {
            return nullptr;
        }
    }
    return fact_ptr;
}

void const* rf_rete_bound_slots(void const* token_ptr,
                                void const* fact_ptr,
                                void const* store_ptr,
                                int64_t depth) noexcept {
    auto const* bound = static_cast<Fact const*>(rf_rete_bound_fact(token_ptr, fact_ptr, depth));
    if (!bound || !store_ptr) {
        return nullptr;
    }
    return static_cast<FactSlotStore const*>(store_ptr)->find(bound);
}

int64_t rf_rete_load_fact_id(void const* fact_ptr, void* slot_out) noexcept {
    auto const* fact = static_cast<Fact const*>(fact_ptr);
    auto& out = *static_cast<FactSlot*>(slot_out);
    if (!fact) {
        out.kind = static_cast<int64_t>(ReteSlotKind::Missing);
        out.payload = 0;
        out.raw = nullptr;
        return 0;
    }
    out.kind = static_cast<int64_t>(ReteSlotKind::Int64);
    out.payload = fact->id;
    out.raw = nullptr;
    return 1;
}

int64_t rf_rete_load_simple(void const* fact_ptr,
                            char const* key_ptr,
                            int64_t key_len,
                            void* slot_out) noexcept {
    rete_detail::g_field_lookups.fetch_add(1, std::memory_order_relaxed);
    auto const* fact = static_cast<Fact const*>(fact_ptr);
    auto& out = *static_cast<FactSlot*>(slot_out);
    if (!fact) {
        out.kind = static_cast<int64_t>(ReteSlotKind::Missing);
        out.payload = 0;
        out.raw = nullptr;
        return 0;
    }
    std::string_view key(key_ptr, static_cast<std::size_t>(key_len));
    auto it = fact->fields.find(key);
    if (it == fact->fields.end()) {
        out.kind = static_cast<int64_t>(ReteSlotKind::Missing);
        out.payload = 0;
        out.raw = nullptr;
        return 0;
    }
    pack_fact_slot(&it->second, out);
    return 1;
}

int64_t rf_rete_load_path(void const* fact_ptr,
                          void const* path_ptr,
                          void* scratch_ptr,
                          int64_t slot_idx,
                          void* slot_out) noexcept {
    rete_detail::g_field_lookups.fetch_add(1, std::memory_order_relaxed);
    auto const* fact = static_cast<Fact const*>(fact_ptr);
    auto& out = *static_cast<FactSlot*>(slot_out);
    if (!fact || !scratch_ptr) {
        out.kind = static_cast<int64_t>(ReteSlotKind::Missing);
        out.payload = 0;
        out.raw = nullptr;
        return 0;
    }
    auto const& segments = *static_cast<std::vector<PathSegment> const*>(path_ptr);
    auto& scratch = *static_cast<ReteScratch*>(scratch_ptr);
    auto& dest = scratch.slots[slot_idx == 0 ? 0 : 1];
    dest = fact->get_field(segments);
    if (!dest.has_value()) {
        out.kind = static_cast<int64_t>(ReteSlotKind::Missing);
        out.payload = 0;
        out.raw = nullptr;
        return 0;
    }
    pack_fact_slot(&*dest, out);
    return 1;
}

int64_t rf_rete_streq(void const* raw_cv, char const* lit_ptr, int64_t lit_len) noexcept {
    auto const& str = std::get<std::string>(*static_cast<ConstraintValue const*>(raw_cv));
    if (lit_len == 0) return 1;
    return std::memcmp(str.data(), lit_ptr, static_cast<std::size_t>(lit_len)) == 0 ? 1 : 0;
}

int64_t rf_rete_compare_raw_lit(void const* raw_cv,
                                int64_t kind,
                                int64_t payload,
                                int64_t op,
                                void const* lit_ptr) noexcept {
    ConstraintValue temp_lhs;
    auto const& lhs = slot_to_value(raw_cv, kind, payload, temp_lhs);
    auto const& rhs = *static_cast<ConstraintValue const*>(lit_ptr);
    return rete_detail::evaluate_compare(static_cast<CompareOp>(op), lhs, rhs) ? 1 : 0;
}

int64_t rf_rete_compare_slots(void const* lhs_slot, void const* rhs_slot, int64_t op) noexcept {
    ConstraintValue temp_lhs;
    ConstraintValue temp_rhs;
    auto const& lhs = fact_slot_to_value(*static_cast<FactSlot const*>(lhs_slot), temp_lhs);
    auto const& rhs = fact_slot_to_value(*static_cast<FactSlot const*>(rhs_slot), temp_rhs);
    return rete_detail::evaluate_compare(static_cast<CompareOp>(op), lhs, rhs) ? 1 : 0;
}

int64_t rf_rete_in_list(void const* raw_cv,
                        int64_t kind,
                        int64_t payload,
                        void const* list_ptr,
                        int64_t negate) noexcept {
    ConstraintValue temp_lhs;
    auto const& lhs = slot_to_value(raw_cv, kind, payload, temp_lhs);
    auto const& list = *static_cast<std::vector<ConstraintValue> const*>(list_ptr);
    bool const found = std::any_of(list.begin(), list.end(), [&](ConstraintValue const& candidate) {
        return rete_detail::evaluate_compare(CompareOp::EQ, lhs, candidate);
    });
    return (negate != 0 ? !found : found) ? 1 : 0;
}

// Normalizes a non-Int64 slot (UInt64 or Double) to floor(x) in int64_t for exact
// integer interval [lo, hi) or exact equality (require_exact != 0) dispatch.
// Returns 1 if out_q is valid; returns 0 if the slot cannot match any integer predicate.
int64_t rf_rete_slot_to_floor_i64(int64_t kind,
                                  int64_t payload,
                                  int64_t* out_q,
                                  int64_t require_exact) noexcept {
    if (kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
        *out_q = payload;
        return 1;
    }
    if (kind == static_cast<int64_t>(ReteSlotKind::UInt64)) {
        uint64_t const u = static_cast<uint64_t>(payload);
        if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            *out_q = static_cast<int64_t>(u);
            return 1;
        }
        if (require_exact != 0) {
            return 0;
        }
        *out_q = std::numeric_limits<int64_t>::max();
        return 1;
    }
    if (kind == static_cast<int64_t>(ReteSlotKind::Double)) {
        double const d = std::bit_cast<double>(payload);
        if (std::isnan(d)) {
            return 0;
        }
        if (d < -9223372036854775808.0) {
            if (require_exact != 0) return 0;
            *out_q = std::numeric_limits<int64_t>::min();
            return 1;
        }
        if (d >= 9223372036854775808.0) {
            if (require_exact != 0) return 0;
            *out_q = std::numeric_limits<int64_t>::max();
            return 1;
        }
        double const fl = std::floor(d);
        // d is finite and floor(d) <= d here; only a fractional value is inexact.
        if (require_exact != 0 && fl < d) {
            return 0;
        }
        *out_q = static_cast<int64_t>(fl);
        return 1;
    }
    return 0;
}

bool is_complex_field_path(std::string_view name) {
    return name.find('.') != std::string_view::npos || name.find('[') != std::string_view::npos;
}

bool is_simple_layout_field(std::string_view name) {
    return !name.empty() && name != "this" && !is_complex_field_path(name);
}

bool is_ordered_compare(CompareOp op) {
    switch (op) {
        case CompareOp::EQ:
        case CompareOp::NE:
        case CompareOp::GT:
        case CompareOp::LT:
        case CompareOp::GE:
        case CompareOp::LE:
            return true;
        default:
            return false;
    }
}

MIR_insn_code_t fail_branch_i64(CompareOp op) {
    switch (op) {
        case CompareOp::EQ: return MIR_BNE;
        case CompareOp::NE: return MIR_BEQ;
        case CompareOp::GT: return MIR_BLE;
        case CompareOp::LT: return MIR_BGE;
        case CompareOp::GE: return MIR_BLT;
        case CompareOp::LE: return MIR_BGT;
        default: throw std::logic_error("Not an ordered i64 compare op");
    }
}

MIR_insn_code_t fail_branch_u64(CompareOp op) {
    switch (op) {
        case CompareOp::EQ: return MIR_BNE;
        case CompareOp::NE: return MIR_BEQ;
        case CompareOp::GT: return MIR_UBLE;
        case CompareOp::LT: return MIR_UBGE;
        case CompareOp::GE: return MIR_UBLT;
        case CompareOp::LE: return MIR_UBGT;
        default: throw std::logic_error("Not an ordered u64 compare op");
    }
}

MIR_insn_code_t fail_branch_double(CompareOp op) {
    switch (op) {
        case CompareOp::EQ: return MIR_DBNE;
        case CompareOp::NE: return MIR_DBEQ;
        case CompareOp::GT: return MIR_DBLE;
        case CompareOp::LT: return MIR_DBGE;
        case CompareOp::GE: return MIR_DBLT;
        case CompareOp::LE: return MIR_DBGT;
        default: throw std::logic_error("Not an ordered double compare op");
    }
}

MIR_insn_code_t pass_branch_double(CompareOp op) {
    switch (op) {
        case CompareOp::EQ: return MIR_DBEQ;
        case CompareOp::NE: return MIR_DBNE;
        case CompareOp::GT: return MIR_DBGT;
        case CompareOp::LT: return MIR_DBLT;
        case CompareOp::GE: return MIR_DBGE;
        case CompareOp::LE: return MIR_DBLE;
        default: throw std::logic_error("Not an ordered double compare op");
    }
}

struct ReteHelpers {
    struct Entry {
        MIR_item_t prototype = nullptr;
        MIR_item_t symbol = nullptr;
    };
    Entry bound_fact;
    Entry bound_slots;
    Entry load_fact_id;
    Entry load_simple;
    Entry load_path;
    Entry streq;
    Entry compare_raw_lit;
    Entry compare_slots;
    Entry in_list;
    Entry slot_to_floor_i64;

    static Entry register_helper(MIR_context_t ctx,
                                 char const* name,
                                 void* address,
                                 MIR_type_t ret_type,
                                 std::initializer_list<MIR_type_t> arg_types) {
        std::vector<MIR_var_t> vars;
        vars.reserve(arg_types.size());
        static char const* const names[] = {"a0", "a1", "a2", "a3", "a4", "a5"};
        std::size_t idx = 0;
        for (MIR_type_t type : arg_types) {
            MIR_var_t v{};
            v.type = type;
            v.name = names[idx++];
            vars.push_back(v);
        }
        std::string proto_name = std::string(name) + "_proto";
        auto prototype = MIR_new_proto_arr(ctx, proto_name.c_str(), 1, &ret_type, vars.size(), vars.data());
        auto symbol = MIR_new_import(ctx, name);
        MIR_load_external(ctx, name, address);
        return Entry{prototype, symbol};
    }

    explicit ReteHelpers(MIR_context_t ctx) {
        bound_fact = register_helper(
            ctx, "rf_rete_bound_fact",
            reinterpret_cast<void*>(rf_rete_bound_fact),
            MIR_T_P, {MIR_T_P, MIR_T_P, MIR_T_I64});
        bound_slots = register_helper(
            ctx, "rf_rete_bound_slots",
            reinterpret_cast<void*>(rf_rete_bound_slots),
            MIR_T_P, {MIR_T_P, MIR_T_P, MIR_T_P, MIR_T_I64});
        load_fact_id = register_helper(
            ctx, "rf_rete_load_fact_id",
            reinterpret_cast<void*>(rf_rete_load_fact_id),
            MIR_T_I64, {MIR_T_P, MIR_T_P});
        load_simple = register_helper(
            ctx, "rf_rete_load_simple",
            reinterpret_cast<void*>(rf_rete_load_simple),
            MIR_T_I64, {MIR_T_P, MIR_T_P, MIR_T_I64, MIR_T_P});
        load_path = register_helper(
            ctx, "rf_rete_load_path",
            reinterpret_cast<void*>(rf_rete_load_path),
            MIR_T_I64, {MIR_T_P, MIR_T_P, MIR_T_P, MIR_T_I64, MIR_T_P});
        streq = register_helper(
            ctx, "rf_rete_streq",
            reinterpret_cast<void*>(rf_rete_streq),
            MIR_T_I64, {MIR_T_P, MIR_T_P, MIR_T_I64});
        compare_raw_lit = register_helper(
            ctx, "rf_rete_compare_raw_lit",
            reinterpret_cast<void*>(rf_rete_compare_raw_lit),
            MIR_T_I64, {MIR_T_P, MIR_T_I64, MIR_T_I64, MIR_T_I64, MIR_T_P});
        compare_slots = register_helper(
            ctx, "rf_rete_compare_slots",
            reinterpret_cast<void*>(rf_rete_compare_slots),
            MIR_T_I64, {MIR_T_P, MIR_T_P, MIR_T_I64});
        in_list = register_helper(
            ctx, "rf_rete_in_list",
            reinterpret_cast<void*>(rf_rete_in_list),
            MIR_T_I64, {MIR_T_P, MIR_T_I64, MIR_T_I64, MIR_T_P, MIR_T_I64});
        slot_to_floor_i64 = register_helper(
            ctx, "rf_rete_slot_to_floor_i64",
            reinterpret_cast<void*>(rf_rete_slot_to_floor_i64),
            MIR_T_I64, {MIR_T_I64, MIR_T_I64, MIR_T_P, MIR_T_I64});
    }
};

// Direct-slot memory operand helpers (base_reg holds FactSlot const*).
inline MIR_op_t slot_kind_op(MIR_context_t ctx, MIR_reg_t base, int32_t slot_id) {
    return MIR_new_mem_op(ctx, MIR_T_I64,
                          static_cast<MIR_disp_t>(slot_id * sizeof(FactSlot) + offsetof(FactSlot, kind)),
                          base, 0, 1);
}
inline MIR_op_t slot_i64_op(MIR_context_t ctx, MIR_reg_t base, int32_t slot_id) {
    return MIR_new_mem_op(ctx, MIR_T_I64,
                          static_cast<MIR_disp_t>(slot_id * sizeof(FactSlot) + offsetof(FactSlot, payload)),
                          base, 0, 1);
}
inline MIR_op_t slot_f64_op(MIR_context_t ctx, MIR_reg_t base, int32_t slot_id) {
    return MIR_new_mem_op(ctx, MIR_T_D,
                          static_cast<MIR_disp_t>(slot_id * sizeof(FactSlot) + offsetof(FactSlot, payload)),
                          base, 0, 1);
}
inline MIR_op_t slot_raw_op(MIR_context_t ctx, MIR_reg_t base, int32_t slot_id) {
    return MIR_new_mem_op(ctx, MIR_T_P,
                          static_cast<MIR_disp_t>(slot_id * sizeof(FactSlot) + offsetof(FactSlot, raw)),
                          base, 0, 1);
}

// =========================================================================
// === FUSED ENTRY-POINT ALPHA ROUTER MIR COMPILER =========================
// =========================================================================

class AlphaRouterMirCompiler {
public:
    AlphaRouterMirCompiler(MIR_context_t ctx,
                           ReteHelpers const& helpers,
                           std::string const& func_name,
                           CompiledAlphaRouter& router,
                           CompiledNetwork& network)
        : ctx_(ctx), helpers_(helpers), router_(router), network_(network) {
        MIR_type_t result = MIR_T_I64;
        MIR_var_t argument{};
        argument.type = MIR_T_P;
        argument.name = "frame";
        function_ = MIR_new_func_arr(ctx_, func_name.c_str(), 1, &result, 1, &argument);
        frame_ = MIR_reg(ctx_, "frame", function_->u.func);
        slots_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "slots");
        fact_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "fact");
        r0_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "r0");
        r1_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "r1");
        r2_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "r2");
        q_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "q");
        d0_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_D, "d0");
        d1_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_D, "d1");
    }

    MIR_item_t compile(EntryPointNode& entry_node,
                       std::unordered_set<ReteNode const*> const& beta_root_set,
                       std::unordered_set<ReteNode const*>& bypassed_roots) {
        // Discover all AlphaExits in the tree rooted at entry_node.
        std::unordered_map<ReteNode const*, std::size_t> node_to_exit;
        discover_exits(&entry_node, node_to_exit, beta_root_set, bypassed_roots);

        dispatch_label_ = MIR_new_label(ctx_);
        auto start = MIR_new_label(ctx_);
        continuations_.push_back(start);
        jump(dispatch_label_);
        mark(start);

        if (router_.exits.empty()) {
            emit(MIR_RET, imm(static_cast<int64_t>(ReteMirStatus::False)));
        } else {
            auto loop_head = MIR_new_label(ctx_);
            auto loop_done = MIR_new_label(ctx_);

            mark(loop_head);
            emit(MIR_MOV, reg(r0_), cur_index());
            emit(MIR_MOV, reg(r1_), fact_count());
            emit(MIR_BGE, label(loop_done), reg(r0_), reg(r1_));

            emit_reload_current_fact();

            // Emit entry node's direct exit (if any) and all Alpha children subtrees.
            if (auto it = node_to_exit.find(&entry_node); it != node_to_exit.end()) {
                emit_record_hit(it->second);
            }
            emit_alpha_children(&entry_node, node_to_exit);

            emit(MIR_MOV, reg(r0_), cur_index());
            emit(MIR_ADD, reg(r0_), reg(r0_), imm(1));
            emit(MIR_MOV, cur_index(), reg(r0_));
            jump(loop_head);

            mark(loop_done);
            emit(MIR_RET, imm(static_cast<int64_t>(ReteMirStatus::True)));
        }

        mark(dispatch_label_);
        std::vector<MIR_op_t> destinations;
        destinations.reserve(continuations_.size() + 1);
        destinations.push_back(continuation());
        for (auto target : continuations_) {
            destinations.push_back(label(target));
        }
        MIR_append_insn(
            ctx_, function_,
            MIR_new_insn_arr(ctx_, MIR_SWITCH, destinations.size(), destinations.data()));
        MIR_finish_func(ctx_);
        return function_;
    }

private:
    static bool can_bypass_to_direct_terminals(ReteNode const* child,
                                               std::unordered_set<ReteNode const*> const& beta_root_set) {
        if (!child || child->kind != NodeKind::CrossProductJoin) return false;
        if (beta_root_set.find(child) == beta_root_set.end()) return false;
        if (child->get_parents().size() != 1) return false;
        auto const* cpj = static_cast<CrossProductJoinNode const*>(child);
        if (!cpj->is_unconstrained()) return false;
        auto const& grandchildren = cpj->get_children_raw();
        if (grandchildren.empty()) return false;
        for (ReteNode const* gc : grandchildren) {
            if (!gc || gc->kind != NodeKind::Terminal) return false;
        }
        return true;
    }

    void discover_exits(ReteNode const* node,
                        std::unordered_map<ReteNode const*, std::size_t>& node_to_exit,
                        std::unordered_set<ReteNode const*> const& beta_root_set,
                        std::unordered_set<ReteNode const*>& bypassed_roots) {
        std::vector<TerminalNode*> direct_terminals;
        std::vector<ReteNode*> non_alpha_children;
        for (auto const& child_weak : node->get_children()) {
            auto child = child_weak.lock();
            if (!child) continue;
            if (child->kind == NodeKind::Alpha) {
                discover_exits(child.get(), node_to_exit, beta_root_set, bypassed_roots);
            } else if (can_bypass_to_direct_terminals(child.get(), beta_root_set)) {
                bypassed_roots.insert(child.get());
                for (ReteNode* gc : child->get_children_raw()) {
                    direct_terminals.push_back(static_cast<TerminalNode*>(gc));
                }
            } else {
                non_alpha_children.push_back(child.get());
            }
        }
        if (!direct_terminals.empty() || !non_alpha_children.empty()) {
            std::size_t const exit_idx = router_.exits.size();
            AlphaExit exit;
            exit.exit_slot = network_.mem_slot_counts.alpha++;
            exit.direct_terminals = std::move(direct_terminals);
            exit.beta_children = std::move(non_alpha_children);
            router_.exits.push_back(std::move(exit));
            node_to_exit[node] = exit_idx;
        }
    }

    MIR_op_t reg(MIR_reg_t v) { return MIR_new_reg_op(ctx_, v); }
    MIR_op_t imm(int64_t v) { return MIR_new_int_op(ctx_, v); }
    MIR_op_t uimm(uint64_t v) { return MIR_new_uint_op(ctx_, v); }
    MIR_op_t ptr_op(void const* p) { return MIR_new_uint_op(ctx_, reinterpret_cast<uintptr_t>(p)); }
    MIR_op_t real(double v) { return MIR_new_double_op(ctx_, v); }
    MIR_op_t ref(MIR_item_t item) { return MIR_new_ref_op(ctx_, item); }
    MIR_op_t label(MIR_label_t l) { return MIR_new_label_op(ctx_, l); }

    MIR_op_t frame_p(std::size_t off) {
        return MIR_new_mem_op(ctx_, MIR_T_P, static_cast<MIR_disp_t>(off), frame_, 0, 1);
    }
    MIR_op_t frame_i64(std::size_t off) {
        return MIR_new_mem_op(ctx_, MIR_T_I64, static_cast<MIR_disp_t>(off), frame_, 0, 1);
    }
    MIR_op_t frame_f64(std::size_t off) {
        return MIR_new_mem_op(ctx_, MIR_T_D, static_cast<MIR_disp_t>(off), frame_, 0, 1);
    }

    MIR_op_t fact_slots_arr() { return frame_p(offsetof(ReteRouterFrame, fact_slots)); }
    MIR_op_t facts_arr() { return frame_p(offsetof(ReteRouterFrame, facts)); }
    MIR_op_t out_hits_arr() { return frame_p(offsetof(ReteRouterFrame, out_hits)); }
    MIR_op_t scratch_ptr() { return frame_p(offsetof(ReteRouterFrame, scratch)); }
    MIR_op_t fact_count() { return frame_i64(offsetof(ReteRouterFrame, fact_count)); }
    MIR_op_t cur_index() { return frame_i64(offsetof(ReteRouterFrame, cur_index)); }
    MIR_op_t hit_count() { return frame_i64(offsetof(ReteRouterFrame, hit_count)); }
    MIR_op_t hit_capacity() { return frame_i64(offsetof(ReteRouterFrame, hit_capacity)); }
    MIR_op_t continuation() { return frame_i64(offsetof(ReteRouterFrame, continuation)); }
    MIR_op_t request_kind() { return frame_i64(offsetof(ReteRouterFrame, request_kind)); }
    MIR_op_t request_index() { return frame_i64(offsetof(ReteRouterFrame, request_index)); }
    MIR_op_t flag_field() { return frame_i64(offsetof(ReteRouterFrame, flag)); }
    MIR_op_t cached_q() { return frame_i64(offsetof(ReteRouterFrame, cached_q)); }

    MIR_op_t lhs_kind() { return frame_i64(offsetof(ReteRouterFrame, lhs) + offsetof(FactSlot, kind)); }
    MIR_op_t lhs_payload() { return frame_i64(offsetof(ReteRouterFrame, lhs) + offsetof(FactSlot, payload)); }
    MIR_op_t lhs_f64() { return frame_f64(offsetof(ReteRouterFrame, lhs) + offsetof(FactSlot, payload)); }
    MIR_op_t lhs_raw() { return frame_p(offsetof(ReteRouterFrame, lhs) + offsetof(FactSlot, raw)); }

    MIR_op_t rhs_kind() { return frame_i64(offsetof(ReteRouterFrame, rhs) + offsetof(FactSlot, kind)); }
    MIR_op_t rhs_payload() { return frame_i64(offsetof(ReteRouterFrame, rhs) + offsetof(FactSlot, payload)); }
    MIR_op_t rhs_f64() { return frame_f64(offsetof(ReteRouterFrame, rhs) + offsetof(FactSlot, payload)); }

    template <class... Operands>
    void emit(MIR_insn_code_t code, Operands... operands) {
        std::array<MIR_op_t, sizeof...(operands)> args{operands...};
        MIR_append_insn(ctx_, function_, MIR_new_insn_arr(ctx_, code, args.size(), args.data()));
    }

    template <class... Operands>
    void call(ReteHelpers::Entry const& helper, MIR_reg_t out, Operands... operands) {
        emit(MIR_CALL, ref(helper.prototype), ref(helper.symbol), reg(out), operands...);
    }

    void mark(MIR_label_t l) { MIR_append_insn(ctx_, function_, l); }
    void jump(MIR_label_t l) { emit(MIR_JMP, label(l)); }

    void emit_reload_current_fact() {
        emit(MIR_MOV, reg(r0_), cur_index());
        emit(MIR_MOV, reg(r1_), fact_slots_arr());
        emit(MIR_MOV, reg(slots_), MIR_new_mem_op(ctx_, MIR_T_P, 0, r1_, r0_, 8));
        emit(MIR_MOV, reg(r1_), facts_arr());
        emit(MIR_MOV, reg(fact_), MIR_new_mem_op(ctx_, MIR_T_P, 0, r1_, r0_, 8));
        if (active_q_) {
            emit(MIR_MOV, reg(q_), cached_q());
        }
    }

    void emit_host_request(ReteHostRequest req, int64_t idx) {
        router_.needs_host_driver = true;
        router_.uses_scratch = true;
        auto resume = MIR_new_label(ctx_);
        int64_t const next_cont = static_cast<int64_t>(continuations_.size());
        continuations_.push_back(resume);
        emit(MIR_MOV, continuation(), imm(next_cont));
        emit(MIR_MOV, request_kind(), imm(static_cast<int64_t>(req)));
        emit(MIR_MOV, request_index(), imm(idx));
        emit(MIR_RET, imm(static_cast<int64_t>(ReteMirStatus::HostRequest)));
        mark(resume);
        emit_reload_current_fact();
    }

    void emit_record_hit(std::size_t exit_idx) {
        emit(MIR_MOV, reg(r0_), hit_count());
        emit(MIR_MOV, reg(r1_), out_hits_arr());
        emit(MIR_MOV, reg(r2_), cur_index());
        if (exit_idx != 0) {
            emit(MIR_ADD, reg(r2_), reg(r2_), uimm(static_cast<uint64_t>(exit_idx) << 32));
        }
        emit(MIR_MOV, MIR_new_mem_op(ctx_, MIR_T_I64, 0, r1_, r0_, 8), reg(r2_));
        emit(MIR_ADD, reg(r0_), reg(r0_), imm(1));
        emit(MIR_MOV, hit_count(), reg(r0_));
        emit(MIR_MOV, reg(r1_), hit_capacity());

        auto after_flush = MIR_new_label(ctx_);
        emit(MIR_BLT, label(after_flush), reg(r0_), reg(r1_));

        auto resume = MIR_new_label(ctx_);
        int64_t const next_cont = static_cast<int64_t>(continuations_.size());
        continuations_.push_back(resume);
        emit(MIR_MOV, continuation(), imm(next_cont));
        emit(MIR_RET, imm(static_cast<int64_t>(ReteMirStatus::FlushHits)));
        mark(resume);
        emit_reload_current_fact();
        mark(after_flush);
    }

    void emit_alpha_node_body(AlphaNode const* node,
                              std::unordered_map<ReteNode const*, std::size_t> const& node_to_exit) {
        if (auto it = node_to_exit.find(node); it != node_to_exit.end()) {
            emit_record_hit(it->second);
        }
        emit_alpha_children(node, node_to_exit);
    }

    void emit_alpha_subtree(AlphaNode const* node,
                            std::unordered_map<ReteNode const*, std::size_t> const& node_to_exit) {
        auto skip_label = MIR_new_label(ctx_);
        emit_alpha_constraint(node->get_constraint(), skip_label);
        emit_alpha_node_body(node, node_to_exit);
        mark(skip_label);
    }

    struct EqDispatchItem {
        int64_t key = 0;
        AlphaNode const* node = nullptr;
    };

    struct IntervalDispatchItem {
        int64_t lo = 0;
        int64_t hi = 0;
        AlphaNode const* leaf = nullptr;
    };

    static bool is_safe_int_bound(int64_t v) noexcept {
        return v > (std::numeric_limits<int64_t>::min() + 2)
            && v < (std::numeric_limits<int64_t>::max() - 2);
    }

    void emit_load_floor_i64(int32_t slot_id, bool require_exact, MIR_label_t fail_label) {
        auto non_i64 = MIR_new_label(ctx_);
        auto loaded = MIR_new_label(ctx_);
        emit(MIR_MOV, reg(r0_), slot_kind_op(ctx_, slots_, slot_id));
        emit(MIR_BNE, label(non_i64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
        emit(MIR_MOV, reg(q_), slot_i64_op(ctx_, slots_, slot_id));
        emit(MIR_MOV, cached_q(), reg(q_));
        jump(loaded);

        mark(non_i64);
        emit(MIR_MOV, reg(r1_), slot_i64_op(ctx_, slots_, slot_id));
        emit(MIR_ADD, reg(r2_), reg(frame_), imm(static_cast<int64_t>(offsetof(ReteRouterFrame, cached_q))));
        call(helpers_.slot_to_floor_i64, r0_, reg(r0_), reg(r1_), reg(r2_), imm(require_exact ? 1 : 0));
        emit(MIR_BF, label(fail_label), reg(r0_));
        emit(MIR_MOV, reg(q_), cached_q());

        mark(loaded);
    }

    void emit_eq_tree(std::span<EqDispatchItem const> items,
                      std::unordered_map<ReteNode const*, std::size_t> const& node_to_exit,
                      MIR_label_t done_label) {
        if (items.empty()) return;
        if (items.size() <= 4) {
            for (auto const& item : items) {
                auto skip = MIR_new_label(ctx_);
                emit(MIR_BNE, label(skip), reg(q_), imm(item.key));
                emit_alpha_node_body(item.node, node_to_exit);
                jump(done_label);
                mark(skip);
            }
            return;
        }
        std::size_t const mid = items.size() / 2;
        auto left_lbl = MIR_new_label(ctx_);
        auto right_lbl = MIR_new_label(ctx_);
        emit(MIR_BLT, label(left_lbl), reg(q_), imm(items[mid].key));
        emit(MIR_BGT, label(right_lbl), reg(q_), imm(items[mid].key));
        emit_alpha_node_body(items[mid].node, node_to_exit);
        jump(done_label);

        mark(left_lbl);
        emit_eq_tree(items.subspan(0, mid), node_to_exit, done_label);
        jump(done_label);

        mark(right_lbl);
        emit_eq_tree(items.subspan(mid + 1), node_to_exit, done_label);
    }

    void emit_interval_tree(std::vector<IntervalDispatchItem> const& items,
                            std::unordered_map<ReteNode const*, std::size_t> const& node_to_exit) {
        if (items.empty()) return;
        if (items.size() <= 4) {
            for (auto const& item : items) {
                auto skip = MIR_new_label(ctx_);
                emit(MIR_BLT, label(skip), reg(q_), imm(item.lo));
                emit(MIR_BGE, label(skip), reg(q_), imm(item.hi));
                emit_alpha_node_body(item.leaf, node_to_exit);
                mark(skip);
            }
            return;
        }

        // Choose median interval midpoint as split pivot for balanced O(log R) pruning.
        std::vector<int64_t> mids;
        mids.reserve(items.size());
        for (auto const& it : items) {
            mids.push_back(it.lo + (it.hi - it.lo) / 2);
        }
        std::nth_element(mids.begin(), mids.begin() + mids.size() / 2, mids.end());
        int64_t const pivot = mids[mids.size() / 2];

        std::vector<IntervalDispatchItem> left;
        std::vector<IntervalDispatchItem> cross;
        std::vector<IntervalDispatchItem> right;
        for (auto const& it : items) {
            if (it.hi <= pivot) {
                left.push_back(it);
            } else if (it.lo >= pivot) {
                right.push_back(it);
            } else {
                cross.push_back(it);
            }
        }

        if (left.empty() && right.empty()) {
            for (auto const& item : items) {
                auto skip = MIR_new_label(ctx_);
                emit(MIR_BLT, label(skip), reg(q_), imm(item.lo));
                emit(MIR_BGE, label(skip), reg(q_), imm(item.hi));
                emit_alpha_node_body(item.leaf, node_to_exit);
                mark(skip);
            }
            return;
        }

        for (auto const& item : cross) {
            auto skip = MIR_new_label(ctx_);
            emit(MIR_BLT, label(skip), reg(q_), imm(item.lo));
            emit(MIR_BGE, label(skip), reg(q_), imm(item.hi));
            emit_alpha_node_body(item.leaf, node_to_exit);
            mark(skip);
        }

        if (!left.empty() && !right.empty()) {
            auto right_lbl = MIR_new_label(ctx_);
            auto sub_done = MIR_new_label(ctx_);
            emit(MIR_BGE, label(right_lbl), reg(q_), imm(pivot));
            emit_interval_tree(left, node_to_exit);
            jump(sub_done);
            mark(right_lbl);
            emit_interval_tree(right, node_to_exit);
            mark(sub_done);
        } else if (!left.empty()) {
            auto sub_done = MIR_new_label(ctx_);
            emit(MIR_BGE, label(sub_done), reg(q_), imm(pivot));
            emit_interval_tree(left, node_to_exit);
            mark(sub_done);
        } else {
            auto sub_done = MIR_new_label(ctx_);
            emit(MIR_BLT, label(sub_done), reg(q_), imm(pivot));
            emit_interval_tree(right, node_to_exit);
            mark(sub_done);
        }
    }

    void emit_alpha_children(ReteNode const* parent,
                             std::unordered_map<ReteNode const*, std::size_t> const& node_to_exit) {
        std::vector<AlphaNode const*> alpha_children;
        for (auto const& child_weak : parent->get_children()) {
            auto child = child_weak.lock();
            if (child && child->kind == NodeKind::Alpha) {
                alpha_children.push_back(static_cast<AlphaNode const*>(child.get()));
            }
        }
        if (alpha_children.empty()) return;

        if (active_q_ || alpha_children.size() < 4 || router_.layout == nullptr) {
            for (AlphaNode const* child : alpha_children) {
                emit_alpha_subtree(child, node_to_exit);
            }
            return;
        }

        // Partition sibling AlphaNodes into:
        //   1. Exact Int64 equality groups (slot == K_i) -> O(log R) binary search tree
        //   2. Half-open Int64 interval groups (slot >= lo_i -> slot < hi_i) -> O(log R + hits) interval tree
        //   3. General linear subtrees
        std::map<int32_t, std::vector<EqDispatchItem>> eq_groups;
        std::map<int32_t, std::vector<IntervalDispatchItem>> interval_groups;
        std::unordered_set<AlphaNode const*> classified;

        for (AlphaNode const* child : alpha_children) {
            auto const& c1 = child->get_constraint();
            if (c1.right_arith_expr || !c1.cached_left_field_path.empty()
                || !is_simple_layout_field(c1.left_field) || !c1.right_literal
                || !std::holds_alternative<int64_t>(*c1.right_literal)) {
                continue;
            }
            int32_t const slot_id = router_.layout->find_slot(c1.left_field);
            if (slot_id < 0) continue;
            int64_t const k1 = std::get<int64_t>(*c1.right_literal);
            if (!is_safe_int_bound(k1)) continue;

            if (c1.op == CompareOp::EQ) {
                eq_groups[slot_id].push_back(EqDispatchItem{k1, child});
                classified.insert(child);
                continue;
            }
            if (c1.op == CompareOp::GE && node_to_exit.find(child) == node_to_exit.end()) {
                AlphaNode const* only_alpha = nullptr;
                std::size_t alpha_count = 0;
                for (auto const& cw : child->get_children()) {
                    auto gc = cw.lock();
                    if (gc && gc->kind == NodeKind::Alpha) {
                        only_alpha = static_cast<AlphaNode const*>(gc.get());
                        ++alpha_count;
                    }
                }
                if (alpha_count == 1 && only_alpha) {
                    auto const& c2 = only_alpha->get_constraint();
                    if (c2.op == CompareOp::LT && !c2.right_arith_expr
                        && c2.cached_left_field_path.empty()
                        && c2.left_field == c1.left_field
                        && c2.right_literal && std::holds_alternative<int64_t>(*c2.right_literal)) {
                        int64_t const k2 = std::get<int64_t>(*c2.right_literal);
                        if (is_safe_int_bound(k2) && k1 < k2) {
                            interval_groups[slot_id].push_back(IntervalDispatchItem{k1, k2, only_alpha});
                            classified.insert(child);
                        }
                    }
                }
            }
        }

        // Only emit tree dispatch for groups with >= 4 distinct branches; return smaller groups to linear.
        for (auto it = eq_groups.begin(); it != eq_groups.end(); ) {
            auto& vec = it->second;
            std::sort(vec.begin(), vec.end(),
                      [](EqDispatchItem const& a, EqDispatchItem const& b) { return a.key < b.key; });
            bool distinct = true;
            for (std::size_t i = 1; i < vec.size(); ++i) {
                if (vec[i].key == vec[i - 1].key) {
                    distinct = false;
                    break;
                }
            }
            if (vec.size() < 4 || !distinct) {
                for (auto const& item : vec) classified.erase(item.node);
                it = eq_groups.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = interval_groups.begin(); it != interval_groups.end(); ) {
            if (it->second.size() < 4) {
                // Re-enable parent AlphaNodes for linear emission (find via alpha_children below).
                std::unordered_set<AlphaNode const*> leaves;
                for (auto const& item : it->second) leaves.insert(item.leaf);
                for (AlphaNode const* child : alpha_children) {
                    if (classified.count(child) == 0) continue;
                    for (auto const& cw : child->get_children()) {
                        auto gc = cw.lock();
                        if (gc && leaves.count(static_cast<AlphaNode const*>(gc.get())) > 0) {
                            classified.erase(child);
                            break;
                        }
                    }
                }
                it = interval_groups.erase(it);
            } else {
                ++it;
            }
        }

        // Emit indexed equality groups.
        for (auto const& [slot_id, items] : eq_groups) {
            auto done_group = MIR_new_label(ctx_);
            emit_load_floor_i64(slot_id, /*require_exact=*/true, done_group);
            active_q_ = true;
            emit_eq_tree(items, node_to_exit, done_group);
            active_q_ = false;
            mark(done_group);
        }

        // Emit indexed interval groups.
        for (auto const& [slot_id, items] : interval_groups) {
            auto done_group = MIR_new_label(ctx_);
            emit_load_floor_i64(slot_id, /*require_exact=*/false, done_group);
            active_q_ = true;
            emit_interval_tree(items, node_to_exit);
            active_q_ = false;
            mark(done_group);
        }

        // Emit remaining general Alpha subtrees.
        for (AlphaNode const* child : alpha_children) {
            if (classified.count(child) == 0) {
                emit_alpha_subtree(child, node_to_exit);
            }
        }
    }

    // Copies a direct slot [slots_ + slot_id*24] into frame->lhs when needed by HostRequest/compare_slots.
    void emit_copy_slot_to_lhs(int32_t slot_id) {
        emit(MIR_MOV, reg(r0_), slot_kind_op(ctx_, slots_, slot_id));
        emit(MIR_MOV, lhs_kind(), reg(r0_));
        emit(MIR_MOV, reg(r0_), slot_i64_op(ctx_, slots_, slot_id));
        emit(MIR_MOV, lhs_payload(), reg(r0_));
        emit(MIR_MOV, reg(r0_), slot_raw_op(ctx_, slots_, slot_id));
        emit(MIR_MOV, lhs_raw(), reg(r0_));
    }

    // Emits test for one AlphaNode constraint: falls through if TRUE, jumps to fail_label if FALSE.
    void emit_alpha_constraint(ParsedConstraint const& c, MIR_label_t fail_label) {
        if (c.op == CompareOp::None) {
            if (!c.right_literal.has_value()) {
                return; // pure binding always passes
            }
            jump(fail_label);
            return;
        }

        int32_t direct_slot = -1;
        if (router_.layout != nullptr && is_simple_layout_field(c.left_field) && c.cached_left_field_path.empty()) {
            direct_slot = router_.layout->find_slot(c.left_field);
        }

        // Check if arithmetic RHS can be inlined directly as native MIR f64 instructions.
        std::optional<ExpressionDescriptor::ScalarAstView> inline_f64_ast;
        if (c.right_arith_expr && c.right_arith_program && router_.layout != nullptr
            && (c.op == CompareOp::EQ || c.op == CompareOp::NE || c.op == CompareOp::GT
                || c.op == CompareOp::GE || c.op == CompareOp::LT || c.op == CompareOp::LE)) {
            auto ast = c.right_arith_program->inspect_ast();
            bool root_double = false;
            if (can_inline_f64_expr(ast, ast.root, root_double) && root_double) {
                inline_f64_ast = std::move(ast);
            }
        }

        // Load into frame->lhs ONLY when not direct-slot OR when HostRequest/regex needs frame->lhs.
        bool const need_lhs_frame = (direct_slot < 0)
            || (c.right_arith_expr.has_value() && !inline_f64_ast.has_value())
            || c.op == CompareOp::Matches
            || c.op == CompareOp::NotMatches;

        if (direct_slot >= 0) {
            emit(MIR_MOV, reg(r0_), slot_kind_op(ctx_, slots_, direct_slot));
            emit(MIR_BEQ, label(fail_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Missing)));
            if (need_lhs_frame) {
                emit_copy_slot_to_lhs(direct_slot);
            }
        } else {
            // Non-slot field ("this" or complex path) -> load into frame->lhs.
            emit(MIR_ADD, reg(r1_), reg(frame_), imm(static_cast<int64_t>(offsetof(ReteRouterFrame, lhs))));
            if (c.left_field == "this") {
                call(helpers_.load_fact_id, r0_, reg(fact_), reg(r1_));
                emit(MIR_BF, label(fail_label), reg(r0_));
            } else if (!c.cached_left_field_path.empty() || is_complex_field_path(c.left_field)) {
                router_.uses_scratch = true;
                if (!c.cached_left_field_path.empty()) {
                    router_.owned_paths.push_back(c.cached_left_field_path);
                } else {
                    router_.owned_paths.push_back(parse_field_path(c.left_field));
                }
                void const* path_ptr = &router_.owned_paths.back();
                emit(MIR_MOV, reg(r2_), scratch_ptr());
                call(helpers_.load_path, r0_, reg(fact_), ptr_op(path_ptr), reg(r2_), imm(0), reg(r1_));
                emit(MIR_BF, label(fail_label), reg(r0_));
            } else {
                std::string_view interned = StringInterner::instance().intern(c.left_field);
                call(helpers_.load_simple, r0_, reg(fact_),
                     ptr_op(interned.data()), imm(static_cast<int64_t>(interned.size())), reg(r1_));
                emit(MIR_BF, label(fail_label), reg(r0_));
            }
        }

        // Helper lambdas returning MIR memory operands for LHS (either direct [slots_ + off] or frame->lhs).
        auto cur_lhs_kind = [&]() {
            return direct_slot >= 0 ? slot_kind_op(ctx_, slots_, direct_slot) : lhs_kind();
        };
        auto cur_lhs_i64 = [&]() {
            return direct_slot >= 0 ? slot_i64_op(ctx_, slots_, direct_slot) : lhs_payload();
        };
        auto cur_lhs_f64 = [&]() {
            return direct_slot >= 0 ? slot_f64_op(ctx_, slots_, direct_slot) : lhs_f64();
        };
        auto cur_lhs_raw = [&]() {
            return direct_slot >= 0 ? slot_raw_op(ctx_, slots_, direct_slot) : lhs_raw();
        };

        // --- IN / NOT IN ---
        if (c.op == CompareOp::In || c.op == CompareOp::NotIn) {
            if (!c.right_value_list) {
                throw std::logic_error("IN predicate is missing its literal list");
            }
            bool const negate = (c.op == CompareOp::NotIn);
            router_.owned_value_lists.push_back(*c.right_value_list);
            auto const& list = router_.owned_value_lists.back();

            bool const all_i64 = !list.empty() && list.size() <= kMaxInlineInListSize
                && std::all_of(list.begin(), list.end(), [](ConstraintValue const& v) {
                       return std::holds_alternative<int64_t>(v);
                   });
            auto pass_here = MIR_new_label(ctx_);
            if (all_i64) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), cur_lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
                emit(MIR_MOV, reg(r0_), cur_lhs_i64());
                MIR_label_t const on_match = negate ? fail_label : pass_here;
                for (auto const& v : list) {
                    emit(MIR_BEQ, label(on_match), reg(r0_), imm(std::get<int64_t>(v)));
                }
                jump(negate ? pass_here : fail_label);
                mark(slow);
            }
            emit(MIR_MOV, reg(r0_), cur_lhs_raw());
            emit(MIR_MOV, reg(r1_), cur_lhs_kind());
            emit(MIR_MOV, reg(r2_), cur_lhs_i64());
            call(helpers_.in_list, r0_, reg(r0_), reg(r1_), reg(r2_), ptr_op(&list), imm(negate ? 1 : 0));
            emit(MIR_BF, label(fail_label), reg(r0_));
            mark(pass_here);
            return;
        }

        // --- Arithmetic expression RHS ---
        if (c.right_arith_expr) {
            if (!c.right_arith_program) {
                throw std::logic_error("Scalar expression reached RETE without MIR lowering");
            }
            int64_t const expr_idx = static_cast<int64_t>(router_.arith_exprs.size());
            router_.arith_exprs.push_back(c.right_arith_program);

            if (inline_f64_ast.has_value()) {
                auto error_label = MIR_new_label(ctx_);
                auto pass_here = MIR_new_label(ctx_);
                emit_inline_f64_expr(*inline_f64_ast, inline_f64_ast->root, d1_, fail_label, error_label);
                // IEEE-754 finiteness check: (d1 - d1) == 0.0 iff finite (false for +/-Inf and NaN).
                emit(MIR_DSUB, reg(d0_), reg(d1_), reg(d1_));
                emit(MIR_DBNE, label(error_label), reg(d0_), real(0.0));

                // Compare LHS against d1_ directly in registers.
                auto lhs_is_i64 = MIR_new_label(ctx_);
                auto lhs_is_u64 = MIR_new_label(ctx_);
                auto lhs_is_f64 = MIR_new_label(ctx_);
                auto cmp_f64 = MIR_new_label(ctx_);

                emit(MIR_MOV, reg(r0_), cur_lhs_kind());
                emit(MIR_BEQ, label(lhs_is_f64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Double)));
                emit(MIR_BEQ, label(lhs_is_i64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
                emit(MIR_BEQ, label(lhs_is_u64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::UInt64)));
                jump(c.op == CompareOp::NE ? pass_here : fail_label);

                mark(lhs_is_f64);
                emit(MIR_DMOV, reg(d0_), cur_lhs_f64());
                jump(cmp_f64);

                mark(lhs_is_i64);
                emit(MIR_MOV, reg(r0_), cur_lhs_i64());
                emit(MIR_I2D, reg(d0_), reg(r0_));
                jump(cmp_f64);

                mark(lhs_is_u64);
                emit(MIR_MOV, reg(r0_), cur_lhs_i64());
                emit(MIR_UI2D, reg(d0_), reg(r0_));

                mark(cmp_f64);
                emit(pass_branch_double(c.op), label(pass_here), reg(d0_), reg(d1_));
                jump(fail_label);

                // Cold path: only reached on actual WrongType / DivideByZero / NonFinite runtime error.
                // Re-enters host evaluator so the exact canonical C++ exception is thrown.
                mark(error_label);
                emit_host_request(ReteHostRequest::EvalArithRhs, expr_idx);
                jump(fail_label);

                mark(pass_here);
                return;
            }

            emit_host_request(ReteHostRequest::EvalArithRhs, expr_idx);
            emit(MIR_MOV, reg(r0_), rhs_kind());
            emit(MIR_BEQ, label(fail_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Missing)));

            if (c.op == CompareOp::Matches || c.op == CompareOp::NotMatches) {
                emit_host_request(ReteHostRequest::MatchDynamicRegex, c.op == CompareOp::NotMatches ? 1 : 0);
                emit(MIR_MOV, reg(r0_), flag_field());
                emit(MIR_BF, label(fail_label), reg(r0_));
                return;
            }
            auto pass_here = MIR_new_label(ctx_);
            if (is_ordered_compare(c.op)) {
                auto check_double = MIR_new_label(ctx_);
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), lhs_kind());
                emit(MIR_MOV, reg(r1_), rhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), reg(r1_));

                emit(MIR_BNE, label(check_double), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
                emit(MIR_MOV, reg(r0_), lhs_payload());
                emit(MIR_MOV, reg(r1_), rhs_payload());
                emit(fail_branch_i64(c.op), label(fail_label), reg(r0_), reg(r1_));
                jump(pass_here);

                mark(check_double);
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Double)));
                emit(MIR_DMOV, reg(d0_), lhs_f64());
                emit(MIR_DMOV, reg(d1_), rhs_f64());
                emit(fail_branch_double(c.op), label(fail_label), reg(d0_), reg(d1_));
                jump(pass_here);

                mark(slow);
            }
            emit(MIR_ADD, reg(r0_), reg(frame_), imm(static_cast<int64_t>(offsetof(ReteRouterFrame, lhs))));
            emit(MIR_ADD, reg(r1_), reg(frame_), imm(static_cast<int64_t>(offsetof(ReteRouterFrame, rhs))));
            call(helpers_.compare_slots, r0_, reg(r0_), reg(r1_), imm(static_cast<int64_t>(c.op)));
            emit(MIR_BF, label(fail_label), reg(r0_));
            mark(pass_here);
            return;
        }

        // --- Literal RHS ---
        ConstraintValue const lit = c.right_literal.value_or(ConstraintValue{NilValue{}});

        if (c.op == CompareOp::Matches || c.op == CompareOp::NotMatches) {
            if (auto const* pattern_str = std::get_if<std::string>(&lit)) {
                int64_t const re_idx = static_cast<int64_t>(router_.compiled_regexes.size());
                router_.compiled_regexes.push_back(
                    ReteCompiledRegex{std::regex(*pattern_str), c.op == CompareOp::NotMatches});
                emit_host_request(ReteHostRequest::MatchCompiledRegex, re_idx);
                emit(MIR_MOV, reg(r0_), flag_field());
                emit(MIR_BF, label(fail_label), reg(r0_));
                return;
            }
            jump(fail_label);
            return;
        }

        if (c.op == CompareOp::HasFlag) {
            auto mask = rete_detail::bit_mask_value(lit);
            if (!mask || *mask == 0) {
                jump(fail_label);
                return;
            }
            auto check_mask = MIR_new_label(ctx_);
            emit(MIR_MOV, reg(r0_), cur_lhs_kind());
            emit(MIR_BEQ, label(check_mask), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::UInt64)));
            emit(MIR_BNE, label(fail_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
            emit(MIR_MOV, reg(r0_), cur_lhs_i64());
            emit(MIR_BLT, label(fail_label), reg(r0_), imm(0));
            mark(check_mask);
            emit(MIR_MOV, reg(r0_), cur_lhs_i64());
            emit(MIR_AND, reg(r0_), reg(r0_), uimm(*mask));
            emit(MIR_BNE, label(fail_label), reg(r0_), uimm(*mask));
            return;
        }

        router_.owned_literals.push_back(lit);
        ConstraintValue const& stored_lit = router_.owned_literals.back();
        void const* lit_ptr = &stored_lit;

        auto pass_here = MIR_new_label(ctx_);
        if (is_ordered_compare(c.op)) {
            if (auto const* v = std::get_if<int64_t>(&stored_lit)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), cur_lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
                emit(MIR_MOV, reg(r0_), cur_lhs_i64());
                emit(fail_branch_i64(c.op), label(fail_label), reg(r0_), imm(*v));
                jump(pass_here);
                mark(slow);
            } else if (auto const* v = std::get_if<uint64_t>(&stored_lit)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), cur_lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::UInt64)));
                emit(MIR_MOV, reg(r0_), cur_lhs_i64());
                emit(fail_branch_u64(c.op), label(fail_label), reg(r0_), uimm(*v));
                jump(pass_here);
                mark(slow);
            } else if (auto const* v = std::get_if<double>(&stored_lit)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), cur_lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Double)));
                emit(MIR_DMOV, reg(d0_), cur_lhs_f64());
                emit(fail_branch_double(c.op), label(fail_label), reg(d0_), real(*v));
                jump(pass_here);
                mark(slow);
            } else if (auto const* v = std::get_if<bool>(&stored_lit);
                       v && (c.op == CompareOp::EQ || c.op == CompareOp::NE)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), cur_lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Bool)));
                emit(MIR_MOV, reg(r0_), cur_lhs_i64());
                emit(c.op == CompareOp::EQ ? MIR_BNE : MIR_BEQ, label(fail_label), reg(r0_), imm(*v ? 1 : 0));
                jump(pass_here);
                mark(slow);
            } else if (auto const* s = std::get_if<std::string>(&stored_lit);
                       s && (c.op == CompareOp::EQ || c.op == CompareOp::NE)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), cur_lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::String)));
                emit(MIR_MOV, reg(r0_), cur_lhs_i64());
                if (c.op == CompareOp::EQ) {
                    emit(MIR_BNE, label(fail_label), reg(r0_), imm(static_cast<int64_t>(s->size())));
                    emit(MIR_MOV, reg(r0_), cur_lhs_raw());
                    call(helpers_.streq, r0_, reg(r0_), ptr_op(s->data()), imm(static_cast<int64_t>(s->size())));
                    emit(MIR_BF, label(fail_label), reg(r0_));
                    jump(pass_here);
                } else {
                    emit(MIR_BNE, label(pass_here), reg(r0_), imm(static_cast<int64_t>(s->size())));
                    emit(MIR_MOV, reg(r0_), cur_lhs_raw());
                    call(helpers_.streq, r0_, reg(r0_), ptr_op(s->data()), imm(static_cast<int64_t>(s->size())));
                    emit(MIR_BT, label(fail_label), reg(r0_));
                    jump(pass_here);
                }
                mark(slow);
            }
        }

        emit(MIR_MOV, reg(r0_), cur_lhs_raw());
        emit(MIR_MOV, reg(r1_), cur_lhs_kind());
        emit(MIR_MOV, reg(r2_), cur_lhs_i64());
        call(helpers_.compare_raw_lit, r0_, reg(r0_), reg(r1_), reg(r2_),
             imm(static_cast<int64_t>(c.op)), ptr_op(lit_ptr));
        emit(MIR_BF, label(fail_label), reg(r0_));
        mark(pass_here);
    }

    bool can_inline_f64_expr(ExpressionDescriptor::ScalarAstView const& ast,
                             std::size_t idx,
                             bool& guaranteed_double) const {
        if (idx >= ast.nodes.size() || !ast.variables || !router_.layout) {
            return false;
        }
        auto const& node = ast.nodes[idx];
        switch (node.op) {
            case ExpressionDescriptor::ScalarOp::Literal: {
                if (!node.literal) return false;
                if (std::holds_alternative<double>(*node.literal)) {
                    guaranteed_double = true;
                    return true;
                }
                if (std::holds_alternative<int64_t>(*node.literal)
                    || std::holds_alternative<uint64_t>(*node.literal)) {
                    guaranteed_double = false;
                    return true;
                }
                return false;
            }
            case ExpressionDescriptor::ScalarOp::Variable: {
                if (node.argument >= ast.variables->size()) return false;
                auto const& var = (*ast.variables)[node.argument];
                if (var.field != "this" || var.binding.size() <= 1 || var.binding[0] != '$') {
                    return false;
                }
                std::string const field_name = var.binding.substr(1);
                if (!is_simple_layout_field(field_name)) return false;
                if (router_.layout->find_slot(field_name) < 0) return false;
                guaranteed_double = false;
                return true;
            }
            case ExpressionDescriptor::ScalarOp::Neg:
            case ExpressionDescriptor::ScalarOp::Plus: {
                bool child_double = false;
                if (!can_inline_f64_expr(ast, node.left, child_double) || !child_double) {
                    return false;
                }
                guaranteed_double = true;
                return true;
            }
            case ExpressionDescriptor::ScalarOp::Div: {
                bool ld = false;
                bool rd = false;
                if (!can_inline_f64_expr(ast, node.left, ld)
                    || !can_inline_f64_expr(ast, node.right, rd)) {
                    return false;
                }
                guaranteed_double = true;
                return true;
            }
            case ExpressionDescriptor::ScalarOp::Add:
            case ExpressionDescriptor::ScalarOp::Sub:
            case ExpressionDescriptor::ScalarOp::Mul: {
                bool ld = false;
                bool rd = false;
                if (!can_inline_f64_expr(ast, node.left, ld)
                    || !can_inline_f64_expr(ast, node.right, rd)) {
                    return false;
                }
                if (!ld && !rd) {
                    return false;
                }
                guaranteed_double = true;
                return true;
            }
            default:
                return false;
        }
    }

    void emit_inline_f64_expr(ExpressionDescriptor::ScalarAstView const& ast,
                              std::size_t idx,
                              MIR_reg_t dst,
                              MIR_label_t missing_label,
                              MIR_label_t error_label) {
        auto const& node = ast.nodes[idx];
        switch (node.op) {
            case ExpressionDescriptor::ScalarOp::Literal: {
                if (auto const* d = std::get_if<double>(node.literal)) {
                    emit(MIR_DMOV, reg(dst), real(*d));
                } else if (auto const* i = std::get_if<int64_t>(node.literal)) {
                    emit(MIR_DMOV, reg(dst), real(static_cast<double>(*i)));
                } else {
                    emit(MIR_DMOV, reg(dst), real(static_cast<double>(std::get<uint64_t>(*node.literal))));
                }
                return;
            }
            case ExpressionDescriptor::ScalarOp::Variable: {
                auto const& var = (*ast.variables)[node.argument];
                int32_t const slot_id = router_.layout->find_slot(var.binding.substr(1));
                auto is_f64 = MIR_new_label(ctx_);
                auto is_i64 = MIR_new_label(ctx_);
                auto is_u64 = MIR_new_label(ctx_);
                auto done = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), slot_kind_op(ctx_, slots_, slot_id));
                emit(MIR_BEQ, label(is_f64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Double)));
                emit(MIR_BEQ, label(is_i64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
                emit(MIR_BEQ, label(is_u64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::UInt64)));
                emit(MIR_BEQ, label(missing_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Missing)));
                jump(error_label);

                mark(is_f64);
                emit(MIR_DMOV, reg(dst), slot_f64_op(ctx_, slots_, slot_id));
                jump(done);

                mark(is_i64);
                emit(MIR_MOV, reg(r0_), slot_i64_op(ctx_, slots_, slot_id));
                emit(MIR_I2D, reg(dst), reg(r0_));
                jump(done);

                mark(is_u64);
                emit(MIR_MOV, reg(r0_), slot_i64_op(ctx_, slots_, slot_id));
                emit(MIR_UI2D, reg(dst), reg(r0_));
                mark(done);
                return;
            }
            case ExpressionDescriptor::ScalarOp::Plus:
                emit_inline_f64_expr(ast, node.left, dst, missing_label, error_label);
                return;
            case ExpressionDescriptor::ScalarOp::Neg:
                emit_inline_f64_expr(ast, node.left, dst, missing_label, error_label);
                emit(MIR_DNEG, reg(dst), reg(dst));
                return;
            case ExpressionDescriptor::ScalarOp::Add:
            case ExpressionDescriptor::ScalarOp::Sub:
            case ExpressionDescriptor::ScalarOp::Mul:
            case ExpressionDescriptor::ScalarOp::Div: {
                std::string const rname = "dtmp_" + std::to_string(tmp_dreg_seq_++);
                MIR_reg_t const rhs_reg = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_D, rname.c_str());
                emit_inline_f64_expr(ast, node.left, dst, missing_label, error_label);
                emit_inline_f64_expr(ast, node.right, rhs_reg, missing_label, error_label);
                if (node.op == ExpressionDescriptor::ScalarOp::Add) {
                    emit(MIR_DADD, reg(dst), reg(dst), reg(rhs_reg));
                } else if (node.op == ExpressionDescriptor::ScalarOp::Sub) {
                    emit(MIR_DSUB, reg(dst), reg(dst), reg(rhs_reg));
                } else if (node.op == ExpressionDescriptor::ScalarOp::Mul) {
                    emit(MIR_DMUL, reg(dst), reg(dst), reg(rhs_reg));
                } else {
                    emit(MIR_DBEQ, label(error_label), reg(rhs_reg), real(0.0));
                    emit(MIR_DDIV, reg(dst), reg(dst), reg(rhs_reg));
                }
                return;
            }
            default:
                throw std::logic_error("Unexpected non-inlineable node in emit_inline_f64_expr");
        }
    }

    MIR_context_t ctx_;
    ReteHelpers const& helpers_;
    CompiledAlphaRouter& router_;
    CompiledNetwork& network_;
    MIR_item_t function_ = nullptr;
    MIR_reg_t frame_ = 0;
    MIR_reg_t slots_ = 0;
    MIR_reg_t fact_ = 0;
    MIR_reg_t r0_ = 0;
    MIR_reg_t r1_ = 0;
    MIR_reg_t r2_ = 0;
    MIR_reg_t q_ = 0;
    MIR_reg_t d0_ = 0;
    MIR_reg_t d1_ = 0;
    bool active_q_ = false;
    uint32_t tmp_dreg_seq_ = 0;
    MIR_label_t dispatch_label_ = nullptr;
    std::vector<MIR_label_t> continuations_;
};

// =========================================================================
// === DIRECT-SLOT BETA / JOIN / ACCUMULATE / UNNEST MIR COMPILER ==========
// =========================================================================

class PredicateMirCompiler {
public:
    PredicateMirCompiler(MIR_context_t ctx,
                         ReteHelpers const& helpers,
                         std::string const& func_name,
                         RetePredicateProgram& program,
                         CompiledNetwork const& network,
                         std::string const& right_fact_type,
                         std::map<std::string, int> const* bindings,
                         std::map<std::string, std::string> const* binding_types,
                         std::map<std::string, std::string> const* scalar_fields,
                         bool allow_default_nil_rhs)
        : ctx_(ctx),
          helpers_(helpers),
          program_(program),
          network_(network),
          right_layout_(right_fact_type.empty() ? nullptr : network.layout_for_type(right_fact_type)),
          bindings_(bindings),
          binding_types_(binding_types),
          scalar_fields_(scalar_fields),
          allow_default_nil_rhs_(allow_default_nil_rhs) {
        program_.bindings = bindings_;
        program_.scalar_fields = scalar_fields_;
        MIR_type_t result = MIR_T_I64;
        MIR_var_t argument{};
        argument.type = MIR_T_P;
        argument.name = "frame";
        function_ = MIR_new_func_arr(ctx_, func_name.c_str(), 1, &result, 1, &argument);
        frame_ = MIR_reg(ctx_, "frame", function_->u.func);
        fact_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "fact");
        fact_slots_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "fact_slots");
        bound_fact_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "bound_fact");
        bound_slots_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "bound_slots");
        r0_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "r0");
        r1_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "r1");
        r2_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "r2");
        d0_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_D, "d0");
        d1_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_D, "d1");
    }

    MIR_item_t compile_flat(std::span<ParsedConstraint const> constraints) {
        begin_function(any_needs_host(constraints));
        auto pass_label = MIR_new_label(ctx_);
        auto fail_label = MIR_new_label(ctx_);

        for (auto const& c : constraints) {
            auto next_label = MIR_new_label(ctx_);
            emit_constraint(c, next_label, fail_label);
            mark(next_label);
        }
        jump(pass_label);
        return finish_function(pass_label, fail_label);
    }

    MIR_item_t compile_tree(ConstraintNode const* root, std::span<ParsedConstraint const> constraints) {
        begin_function(any_needs_host(constraints));
        auto pass_label = MIR_new_label(ctx_);
        auto fail_label = MIR_new_label(ctx_);

        if (!root) {
            for (auto const& c : constraints) {
                auto next_label = MIR_new_label(ctx_);
                emit_constraint(c, next_label, fail_label);
                mark(next_label);
            }
            jump(pass_label);
        } else {
            std::size_t leaf = 0;
            emit_tree_node(root, constraints, leaf, 0, pass_label, fail_label);
        }
        return finish_function(pass_label, fail_label);
    }

private:
    static bool constraint_needs_host(ParsedConstraint const& c) {
        return c.right_arith_expr.has_value()
            || c.op == CompareOp::Matches
            || c.op == CompareOp::NotMatches;
    }

    static bool any_needs_host(std::span<ParsedConstraint const> constraints) {
        for (auto const& c : constraints) {
            if (constraint_needs_host(c)) return true;
        }
        return false;
    }

    FactTypeLayout const* layout_for_binding(std::string const& binding) const noexcept {
        if (!binding_types_) return nullptr;
        auto it = binding_types_->find(binding);
        if (it == binding_types_->end() || it->second.empty()) return nullptr;
        return network_.layout_for_type(it->second);
    }

    MIR_op_t reg(MIR_reg_t v) { return MIR_new_reg_op(ctx_, v); }
    MIR_op_t imm(int64_t v) { return MIR_new_int_op(ctx_, v); }
    MIR_op_t uimm(uint64_t v) { return MIR_new_uint_op(ctx_, v); }
    MIR_op_t ptr_op(void const* p) { return MIR_new_uint_op(ctx_, reinterpret_cast<uintptr_t>(p)); }
    MIR_op_t real(double v) { return MIR_new_double_op(ctx_, v); }
    MIR_op_t ref(MIR_item_t item) { return MIR_new_ref_op(ctx_, item); }
    MIR_op_t label(MIR_label_t l) { return MIR_new_label_op(ctx_, l); }

    MIR_op_t frame_p(std::size_t offset) {
        return MIR_new_mem_op(ctx_, MIR_T_P, static_cast<MIR_disp_t>(offset), frame_, 0, 1);
    }
    MIR_op_t frame_i64(std::size_t offset) {
        return MIR_new_mem_op(ctx_, MIR_T_I64, static_cast<MIR_disp_t>(offset), frame_, 0, 1);
    }
    MIR_op_t frame_f64(std::size_t offset) {
        return MIR_new_mem_op(ctx_, MIR_T_D, static_cast<MIR_disp_t>(offset), frame_, 0, 1);
    }

    MIR_op_t continuation() { return frame_i64(offsetof(ReteMirFrame, continuation)); }
    MIR_op_t request_kind() { return frame_i64(offsetof(ReteMirFrame, request_kind)); }
    MIR_op_t request_index() { return frame_i64(offsetof(ReteMirFrame, request_index)); }
    MIR_op_t flag_field() { return frame_i64(offsetof(ReteMirFrame, flag)); }

    MIR_op_t lhs_kind() { return frame_i64(offsetof(ReteMirFrame, lhs) + offsetof(FactSlot, kind)); }
    MIR_op_t lhs_payload() { return frame_i64(offsetof(ReteMirFrame, lhs) + offsetof(FactSlot, payload)); }
    MIR_op_t lhs_f64() { return frame_f64(offsetof(ReteMirFrame, lhs) + offsetof(FactSlot, payload)); }
    MIR_op_t lhs_raw() { return frame_p(offsetof(ReteMirFrame, lhs) + offsetof(FactSlot, raw)); }

    MIR_op_t rhs_kind() { return frame_i64(offsetof(ReteMirFrame, rhs) + offsetof(FactSlot, kind)); }
    MIR_op_t rhs_payload() { return frame_i64(offsetof(ReteMirFrame, rhs) + offsetof(FactSlot, payload)); }
    MIR_op_t rhs_f64() { return frame_f64(offsetof(ReteMirFrame, rhs) + offsetof(FactSlot, payload)); }
    MIR_op_t rhs_raw() { return frame_p(offsetof(ReteMirFrame, rhs) + offsetof(FactSlot, raw)); }

    template <class... Operands>
    void emit(MIR_insn_code_t code, Operands... operands) {
        std::array<MIR_op_t, sizeof...(operands)> args{operands...};
        MIR_append_insn(ctx_, function_, MIR_new_insn_arr(ctx_, code, args.size(), args.data()));
    }

    template <class... Operands>
    void call(ReteHelpers::Entry const& helper, MIR_reg_t out, Operands... operands) {
        emit(MIR_CALL, ref(helper.prototype), ref(helper.symbol), reg(out), operands...);
    }

    void mark(MIR_label_t l) { MIR_append_insn(ctx_, function_, l); }
    void jump(MIR_label_t l) { emit(MIR_JMP, label(l)); }

    void begin_function(bool needs_host) {
        program_.needs_host_driver = needs_host;
        if (needs_host) {
            program_.uses_scratch = true;
            dispatch_label_ = MIR_new_label(ctx_);
            auto start = MIR_new_label(ctx_);
            continuations_.push_back(start);
            jump(dispatch_label_);
            mark(start);
        }
        emit(MIR_MOV, reg(fact_), frame_p(offsetof(ReteMirFrame, fact)));
        emit(MIR_MOV, reg(fact_slots_), frame_p(offsetof(ReteMirFrame, fact_slots)));
    }

    MIR_item_t finish_function(MIR_label_t pass_label, MIR_label_t fail_label) {
        mark(pass_label);
        emit(MIR_RET, imm(static_cast<int64_t>(ReteMirStatus::True)));
        mark(fail_label);
        emit(MIR_RET, imm(static_cast<int64_t>(ReteMirStatus::False)));

        if (program_.needs_host_driver) {
            mark(dispatch_label_);
            std::vector<MIR_op_t> destinations;
            destinations.reserve(continuations_.size() + 1);
            destinations.push_back(continuation());
            for (auto target : continuations_) {
                destinations.push_back(label(target));
            }
            MIR_append_insn(
                ctx_, function_,
                MIR_new_insn_arr(ctx_, MIR_SWITCH, destinations.size(), destinations.data()));
        }
        MIR_finish_func(ctx_);
        return function_;
    }

    void emit_host_request(ReteHostRequest req, int64_t idx) {
        auto resume = MIR_new_label(ctx_);
        int64_t const next_cont = static_cast<int64_t>(continuations_.size());
        continuations_.push_back(resume);
        emit(MIR_MOV, continuation(), imm(next_cont));
        emit(MIR_MOV, request_kind(), imm(static_cast<int64_t>(req)));
        emit(MIR_MOV, request_index(), imm(idx));
        emit(MIR_RET, imm(static_cast<int64_t>(ReteMirStatus::HostRequest)));
        mark(resume);
        emit(MIR_MOV, reg(fact_), frame_p(offsetof(ReteMirFrame, fact)));
        emit(MIR_MOV, reg(fact_slots_), frame_p(offsetof(ReteMirFrame, fact_slots)));
    }

    void emit_copy_slot_to_frame(MIR_reg_t slot_base, int32_t slot_id, int64_t dest_idx) {
        auto dk = dest_idx == 0 ? lhs_kind() : rhs_kind();
        auto dp = dest_idx == 0 ? lhs_payload() : rhs_payload();
        auto dr = dest_idx == 0 ? lhs_raw() : rhs_raw();
        emit(MIR_MOV, reg(r0_), slot_kind_op(ctx_, slot_base, slot_id));
        emit(MIR_MOV, dk, reg(r0_));
        emit(MIR_MOV, reg(r0_), slot_i64_op(ctx_, slot_base, slot_id));
        emit(MIR_MOV, dp, reg(r0_));
        emit(MIR_MOV, reg(r0_), slot_raw_op(ctx_, slot_base, slot_id));
        emit(MIR_MOV, dr, reg(r0_));
    }

    // Loads field into frame->lhs (slot_idx==0) or frame->rhs (slot_idx==1).
    // Uses direct [slot_base + slot_id*24] read when layout has the field and slot_base != nullptr!
    void emit_load_field_into_frame(MIR_reg_t target_fact,
                                    MIR_reg_t target_slots,
                                    FactTypeLayout const* layout,
                                    std::string const& field_name,
                                    std::vector<PathSegment> const& cached_path,
                                    int64_t slot_idx,
                                    MIR_label_t fail_label) {
        std::size_t const dest_off = slot_idx == 0 ? offsetof(ReteMirFrame, lhs) : offsetof(ReteMirFrame, rhs);
        if (field_name == "this") {
            emit(MIR_ADD, reg(r1_), reg(frame_), imm(static_cast<int64_t>(dest_off)));
            call(helpers_.load_fact_id, r0_, reg(target_fact), reg(r1_));
            emit(MIR_BF, label(fail_label), reg(r0_));
            return;
        }
        if (layout != nullptr && cached_path.empty() && is_simple_layout_field(field_name)) {
            int32_t const slot_id = layout->find_slot(field_name);
            if (slot_id >= 0) {
                auto slow_lookup = MIR_new_label(ctx_);
                auto loaded = MIR_new_label(ctx_);
                emit(MIR_BF, label(slow_lookup), reg(target_slots));
                emit(MIR_MOV, reg(r0_), slot_kind_op(ctx_, target_slots, slot_id));
                emit(MIR_BEQ, label(fail_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Missing)));
                emit_copy_slot_to_frame(target_slots, slot_id, slot_idx);
                jump(loaded);

                mark(slow_lookup);
                std::string_view interned = StringInterner::instance().intern(field_name);
                emit(MIR_ADD, reg(r1_), reg(frame_), imm(static_cast<int64_t>(dest_off)));
                call(helpers_.load_simple, r0_, reg(target_fact),
                     ptr_op(interned.data()), imm(static_cast<int64_t>(interned.size())), reg(r1_));
                emit(MIR_BF, label(fail_label), reg(r0_));
                mark(loaded);
                return;
            }
        }
        if (!cached_path.empty() || is_complex_field_path(field_name)) {
            program_.uses_scratch = true;
            if (!cached_path.empty()) {
                program_.owned_paths.push_back(cached_path);
            } else {
                program_.owned_paths.push_back(parse_field_path(field_name));
            }
            void const* path_ptr = &program_.owned_paths.back();
            emit(MIR_MOV, reg(r2_), frame_p(offsetof(ReteMirFrame, scratch)));
            emit(MIR_ADD, reg(r1_), reg(frame_), imm(static_cast<int64_t>(dest_off)));
            call(helpers_.load_path, r0_, reg(target_fact), ptr_op(path_ptr), reg(r2_), imm(slot_idx), reg(r1_));
            emit(MIR_BF, label(fail_label), reg(r0_));
            return;
        }
        std::string_view interned = StringInterner::instance().intern(field_name);
        emit(MIR_ADD, reg(r1_), reg(frame_), imm(static_cast<int64_t>(dest_off)));
        call(helpers_.load_simple, r0_, reg(target_fact),
             ptr_op(interned.data()), imm(static_cast<int64_t>(interned.size())), reg(r1_));
        emit(MIR_BF, label(fail_label), reg(r0_));
    }

    bool emit_resolve_bound(std::string const& binding_name,
                            FactTypeLayout const* layout,
                            MIR_label_t fail_label) {
        if (!bindings_) {
            jump(fail_label);
            return false;
        }
        auto it = bindings_->find(binding_name);
        if (it == bindings_->end()) {
            jump(fail_label);
            return false;
        }
        emit(MIR_MOV, reg(r0_), frame_p(offsetof(ReteMirFrame, token)));
        call(helpers_.bound_fact, bound_fact_, reg(r0_), reg(fact_), imm(static_cast<int64_t>(it->second)));
        emit(MIR_BF, label(fail_label), reg(bound_fact_));
        if (layout != nullptr) {
            emit(MIR_MOV, reg(r0_), frame_p(offsetof(ReteMirFrame, token)));
            emit(MIR_MOV, reg(r1_), frame_p(offsetof(ReteMirFrame, slot_store)));
            call(helpers_.bound_slots, bound_slots_, reg(r0_), reg(fact_), reg(r1_),
                 imm(static_cast<int64_t>(it->second)));
        } else {
            emit(MIR_MOV, reg(bound_slots_), imm(0));
        }
        return true;
    }

    void emit_temporal(ParsedTemporalConstraint const& tc,
                       MIR_label_t pass_label,
                       MIR_label_t fail_label) {
        if (tc.op == TemporalOp::None || (tc.op == TemporalOp::Within && tc.window_ms < 0)) {
            jump(fail_label);
            return;
        }
        emit_load_field_into_frame(fact_, fact_slots_, right_layout_, tc.lhs_field, {}, 0, fail_label);
        auto const* rhs_layout = layout_for_binding(tc.rhs_binding_and_field.first);
        if (!emit_resolve_bound(tc.rhs_binding_and_field.first, rhs_layout, fail_label)) {
            return;
        }
        emit_load_field_into_frame(
            bound_fact_, bound_slots_, rhs_layout, tc.rhs_binding_and_field.second, {}, 1, fail_label);

        emit(MIR_MOV, reg(r0_), lhs_kind());
        emit(MIR_BNE, label(fail_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
        emit(MIR_MOV, reg(r0_), rhs_kind());
        emit(MIR_BNE, label(fail_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));

        emit(MIR_MOV, reg(r0_), lhs_payload());
        emit(MIR_MOV, reg(r1_), rhs_payload());
        switch (tc.op) {
            case TemporalOp::After:
                emit(MIR_BLE, label(fail_label), reg(r0_), reg(r1_));
                jump(pass_label);
                break;
            case TemporalOp::Before:
                emit(MIR_BGE, label(fail_label), reg(r0_), reg(r1_));
                jump(pass_label);
                break;
            case TemporalOp::Coincides:
                emit(MIR_BNE, label(fail_label), reg(r0_), reg(r1_));
                jump(pass_label);
                break;
            case TemporalOp::During:
                emit(MIR_BLT, label(fail_label), reg(r0_), reg(r1_));
                jump(pass_label);
                break;
            case TemporalOp::Within: {
                auto lhs_ge = MIR_new_label(ctx_);
                auto check_diff = MIR_new_label(ctx_);
                emit(MIR_BGE, label(lhs_ge), reg(r0_), reg(r1_));
                emit(MIR_SUB, reg(r0_), reg(r1_), reg(r0_));
                jump(check_diff);
                mark(lhs_ge);
                emit(MIR_SUB, reg(r0_), reg(r0_), reg(r1_));
                mark(check_diff);
                emit(MIR_UBGT, label(fail_label), reg(r0_), uimm(static_cast<uint64_t>(tc.window_ms)));
                jump(pass_label);
                break;
            }
            case TemporalOp::None:
                jump(fail_label);
                break;
        }
    }

    void emit_compare_with_literal(CompareOp op,
                                   ConstraintValue const& lit,
                                   MIR_label_t pass_label,
                                   MIR_label_t fail_label) {
        if (op == CompareOp::Matches || op == CompareOp::NotMatches) {
            if (auto const* pattern_str = std::get_if<std::string>(&lit)) {
                int64_t const re_idx = static_cast<int64_t>(program_.compiled_regexes.size());
                program_.compiled_regexes.push_back(
                    ReteCompiledRegex{std::regex(*pattern_str), op == CompareOp::NotMatches});
                emit_host_request(ReteHostRequest::MatchCompiledRegex, re_idx);
                emit(MIR_MOV, reg(r0_), flag_field());
                emit(MIR_BF, label(fail_label), reg(r0_));
                jump(pass_label);
                return;
            }
            jump(fail_label);
            return;
        }

        if (op == CompareOp::HasFlag) {
            auto mask = rete_detail::bit_mask_value(lit);
            if (!mask || *mask == 0) {
                jump(fail_label);
                return;
            }
            auto check_mask = MIR_new_label(ctx_);
            emit(MIR_MOV, reg(r0_), lhs_kind());
            emit(MIR_BEQ, label(check_mask), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::UInt64)));
            emit(MIR_BNE, label(fail_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
            emit(MIR_MOV, reg(r0_), lhs_payload());
            emit(MIR_BLT, label(fail_label), reg(r0_), imm(0));
            mark(check_mask);
            emit(MIR_MOV, reg(r0_), lhs_payload());
            emit(MIR_AND, reg(r0_), reg(r0_), uimm(*mask));
            emit(MIR_BNE, label(fail_label), reg(r0_), uimm(*mask));
            jump(pass_label);
            return;
        }

        program_.owned_literals.push_back(lit);
        ConstraintValue const& stored_lit = program_.owned_literals.back();
        void const* lit_ptr = &stored_lit;

        if (is_ordered_compare(op)) {
            if (auto const* v = std::get_if<int64_t>(&stored_lit)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
                emit(MIR_MOV, reg(r0_), lhs_payload());
                emit(fail_branch_i64(op), label(fail_label), reg(r0_), imm(*v));
                jump(pass_label);
                mark(slow);
            } else if (auto const* v = std::get_if<uint64_t>(&stored_lit)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::UInt64)));
                emit(MIR_MOV, reg(r0_), lhs_payload());
                emit(fail_branch_u64(op), label(fail_label), reg(r0_), uimm(*v));
                jump(pass_label);
                mark(slow);
            } else if (auto const* v = std::get_if<double>(&stored_lit)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Double)));
                emit(MIR_DMOV, reg(d0_), lhs_f64());
                emit(fail_branch_double(op), label(fail_label), reg(d0_), real(*v));
                jump(pass_label);
                mark(slow);
            } else if (auto const* v = std::get_if<bool>(&stored_lit);
                       v && (op == CompareOp::EQ || op == CompareOp::NE)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Bool)));
                emit(MIR_MOV, reg(r0_), lhs_payload());
                emit(op == CompareOp::EQ ? MIR_BNE : MIR_BEQ, label(fail_label), reg(r0_), imm(*v ? 1 : 0));
                jump(pass_label);
                mark(slow);
            } else if (auto const* s = std::get_if<std::string>(&stored_lit);
                       s && (op == CompareOp::EQ || op == CompareOp::NE)) {
                auto slow = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), lhs_kind());
                emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::String)));
                emit(MIR_MOV, reg(r0_), lhs_payload());
                if (op == CompareOp::EQ) {
                    emit(MIR_BNE, label(fail_label), reg(r0_), imm(static_cast<int64_t>(s->size())));
                    emit(MIR_MOV, reg(r0_), lhs_raw());
                    call(helpers_.streq, r0_, reg(r0_), ptr_op(s->data()), imm(static_cast<int64_t>(s->size())));
                    emit(MIR_BF, label(fail_label), reg(r0_));
                    jump(pass_label);
                } else {
                    emit(MIR_BNE, label(pass_label), reg(r0_), imm(static_cast<int64_t>(s->size())));
                    emit(MIR_MOV, reg(r0_), lhs_raw());
                    call(helpers_.streq, r0_, reg(r0_), ptr_op(s->data()), imm(static_cast<int64_t>(s->size())));
                    emit(MIR_BT, label(fail_label), reg(r0_));
                    jump(pass_label);
                }
                mark(slow);
            }
        }

        emit(MIR_MOV, reg(r0_), lhs_raw());
        emit(MIR_MOV, reg(r1_), lhs_kind());
        emit(MIR_MOV, reg(r2_), lhs_payload());
        call(helpers_.compare_raw_lit, r0_, reg(r0_), reg(r1_), reg(r2_),
             imm(static_cast<int64_t>(op)), ptr_op(lit_ptr));
        emit(MIR_BF, label(fail_label), reg(r0_));
        jump(pass_label);
    }

    void emit_compare_slots(CompareOp op, MIR_label_t pass_label, MIR_label_t fail_label) {
        if (op == CompareOp::Matches || op == CompareOp::NotMatches) {
            emit_host_request(ReteHostRequest::MatchDynamicRegex, op == CompareOp::NotMatches ? 1 : 0);
            emit(MIR_MOV, reg(r0_), flag_field());
            emit(MIR_BF, label(fail_label), reg(r0_));
            jump(pass_label);
            return;
        }

        if (is_ordered_compare(op)) {
            auto check_double = MIR_new_label(ctx_);
            auto slow = MIR_new_label(ctx_);

            emit(MIR_MOV, reg(r0_), lhs_kind());
            emit(MIR_MOV, reg(r1_), rhs_kind());
            emit(MIR_BNE, label(slow), reg(r0_), reg(r1_));

            emit(MIR_BNE, label(check_double), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
            emit(MIR_MOV, reg(r0_), lhs_payload());
            emit(MIR_MOV, reg(r1_), rhs_payload());
            emit(fail_branch_i64(op), label(fail_label), reg(r0_), reg(r1_));
            jump(pass_label);

            mark(check_double);
            emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Double)));
            emit(MIR_DMOV, reg(d0_), lhs_f64());
            emit(MIR_DMOV, reg(d1_), rhs_f64());
            emit(fail_branch_double(op), label(fail_label), reg(d0_), reg(d1_));
            jump(pass_label);

            mark(slow);
        }

        emit(MIR_ADD, reg(r0_), reg(frame_), imm(static_cast<int64_t>(offsetof(ReteMirFrame, lhs))));
        emit(MIR_ADD, reg(r1_), reg(frame_), imm(static_cast<int64_t>(offsetof(ReteMirFrame, rhs))));
        call(helpers_.compare_slots, r0_, reg(r0_), reg(r1_), imm(static_cast<int64_t>(op)));
        emit(MIR_BF, label(fail_label), reg(r0_));
        jump(pass_label);
    }

    void emit_in_list(ParsedConstraint const& c, MIR_label_t pass_label, MIR_label_t fail_label) {
        if (!c.right_value_list) {
            throw std::logic_error("IN predicate is missing its literal list");
        }
        bool const negate = (c.op == CompareOp::NotIn);
        program_.owned_value_lists.push_back(*c.right_value_list);
        auto const& list = program_.owned_value_lists.back();

        bool const all_i64 = !list.empty() && list.size() <= kMaxInlineInListSize
            && std::all_of(list.begin(), list.end(), [](ConstraintValue const& v) {
                   return std::holds_alternative<int64_t>(v);
               });
        if (all_i64) {
            auto slow = MIR_new_label(ctx_);
            emit(MIR_MOV, reg(r0_), lhs_kind());
            emit(MIR_BNE, label(slow), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
            emit(MIR_MOV, reg(r0_), lhs_payload());
            MIR_label_t const on_match = negate ? fail_label : pass_label;
            MIR_label_t const on_miss = negate ? pass_label : fail_label;
            for (auto const& v : list) {
                emit(MIR_BEQ, label(on_match), reg(r0_), imm(std::get<int64_t>(v)));
            }
            jump(on_miss);
            mark(slow);
        }

        emit(MIR_MOV, reg(r0_), lhs_raw());
        emit(MIR_MOV, reg(r1_), lhs_kind());
        emit(MIR_MOV, reg(r2_), lhs_payload());
        call(helpers_.in_list, r0_, reg(r0_), reg(r1_), reg(r2_), ptr_op(&list), imm(negate ? 1 : 0));
        emit(MIR_BF, label(fail_label), reg(r0_));
        jump(pass_label);
    }

    void emit_constraint(ParsedConstraint const& c, MIR_label_t pass_label, MIR_label_t fail_label) {
        if (c.temporal_constraint) {
            emit_temporal(*c.temporal_constraint, pass_label, fail_label);
            return;
        }
        if (c.op == CompareOp::None) {
            if (!c.right_literal.has_value()) {
                jump(pass_label);
                return;
            }
            jump(fail_label);
            return;
        }

        if (c.left_binding) {
            auto const* lhs_layout = layout_for_binding(*c.left_binding);
            if (!emit_resolve_bound(*c.left_binding, lhs_layout, fail_label)) {
                return;
            }
            emit_load_field_into_frame(
                bound_fact_, bound_slots_, lhs_layout, c.left_field, c.cached_left_field_path, 0, fail_label);
        } else {
            emit_load_field_into_frame(
                fact_, fact_slots_, right_layout_, c.left_field, c.cached_left_field_path, 0, fail_label);
        }

        if (c.op == CompareOp::In || c.op == CompareOp::NotIn) {
            emit_in_list(c, pass_label, fail_label);
            return;
        }

        if (c.right_bound_field) {
            auto const* rhs_layout = layout_for_binding(c.right_bound_field->first);
            if (!emit_resolve_bound(c.right_bound_field->first, rhs_layout, fail_label)) {
                return;
            }
            emit_load_field_into_frame(
                bound_fact_, bound_slots_, rhs_layout, c.right_bound_field->second,
                c.cached_right_field_path, 1, fail_label);
            emit_compare_slots(c.op, pass_label, fail_label);
            return;
        }

        if (c.right_arith_expr) {
            if (!c.right_arith_program) {
                throw std::logic_error("Scalar expression reached RETE without MIR lowering");
            }
            int64_t const expr_idx = static_cast<int64_t>(program_.arith_exprs.size());
            program_.arith_exprs.push_back(c.right_arith_program);

            if (c.op == CompareOp::EQ || c.op == CompareOp::NE || c.op == CompareOp::GT
                || c.op == CompareOp::GE || c.op == CompareOp::LT || c.op == CompareOp::LE) {
                auto ast = c.right_arith_program->inspect_ast();
                bool root_double = false;
                if (can_inline_f64_expr(ast, ast.root, root_double) && root_double) {
                    auto error_label = MIR_new_label(ctx_);
                    emit_inline_f64_expr(ast, ast.root, d1_, fail_label, error_label);
                    emit(MIR_DSUB, reg(d0_), reg(d1_), reg(d1_));
                    emit(MIR_DBNE, label(error_label), reg(d0_), real(0.0));

                    auto lhs_is_f64 = MIR_new_label(ctx_);
                    auto lhs_is_i64 = MIR_new_label(ctx_);
                    auto lhs_is_u64 = MIR_new_label(ctx_);
                    auto cmp_f64 = MIR_new_label(ctx_);

                    emit(MIR_MOV, reg(r0_), lhs_kind());
                    emit(MIR_BEQ, label(lhs_is_f64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Double)));
                    emit(MIR_BEQ, label(lhs_is_i64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
                    emit(MIR_BEQ, label(lhs_is_u64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::UInt64)));
                    jump(c.op == CompareOp::NE ? pass_label : fail_label);

                    mark(lhs_is_f64);
                    emit(MIR_DMOV, reg(d0_), lhs_f64());
                    jump(cmp_f64);

                    mark(lhs_is_i64);
                    emit(MIR_MOV, reg(r0_), lhs_payload());
                    emit(MIR_I2D, reg(d0_), reg(r0_));
                    jump(cmp_f64);

                    mark(lhs_is_u64);
                    emit(MIR_MOV, reg(r0_), lhs_payload());
                    emit(MIR_UI2D, reg(d0_), reg(r0_));

                    mark(cmp_f64);
                    emit(pass_branch_double(c.op), label(pass_label), reg(d0_), reg(d1_));
                    jump(fail_label);

                    // Cold error path: re-run host evaluator to throw exact canonical C++ exception.
                    mark(error_label);
                    emit_host_request(ReteHostRequest::EvalArithRhs, expr_idx);
                    jump(fail_label);
                    return;
                }
            }

            emit_host_request(ReteHostRequest::EvalArithRhs, expr_idx);
            emit(MIR_MOV, reg(r0_), rhs_kind());
            emit(MIR_BEQ, label(fail_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Missing)));
            emit_compare_slots(c.op, pass_label, fail_label);
            return;
        }

        if (c.right_literal) {
            emit_compare_with_literal(c.op, *c.right_literal, pass_label, fail_label);
            return;
        }

        if (allow_default_nil_rhs_) {
            emit_compare_with_literal(c.op, ConstraintValue{NilValue{}}, pass_label, fail_label);
            return;
        }

        throw std::logic_error("Join constraint has neither right field, expression, nor literal");
    }

    void emit_tree_node(ConstraintNode const* node,
                        std::span<ParsedConstraint const> constraints,
                        std::size_t& leaf,
                        std::size_t depth,
                        MIR_label_t pass_label,
                        MIR_label_t fail_label) {
        if (depth > kMaxConstraintTreeDepth) {
            throw std::length_error("RETE constraint tree nesting limit exceeded");
        }
        if (!node) {
            jump(pass_label);
            return;
        }
        if (node->type == NodeType::LEAF) {
            if (leaf >= constraints.size()) {
                throw std::logic_error("RETE constraint tree leaf index out of range");
            }
            std::size_t const idx = leaf++;
            emit_constraint(constraints[idx], pass_label, fail_label);
            return;
        }
        if (node->type == NodeType::AND) {
            if (node->children.empty()) {
                jump(pass_label);
                return;
            }
            for (std::size_t i = 0; i < node->children.size(); ++i) {
                bool const last = (i + 1 == node->children.size());
                if (last) {
                    emit_tree_node(node->children[i].get(), constraints, leaf, depth + 1, pass_label, fail_label);
                } else {
                    auto next_label = MIR_new_label(ctx_);
                    emit_tree_node(node->children[i].get(), constraints, leaf, depth + 1, next_label, fail_label);
                    mark(next_label);
                }
            }
            return;
        }
        if (node->type == NodeType::OR) {
            if (node->children.empty()) {
                jump(fail_label);
                return;
            }
            for (std::size_t i = 0; i < node->children.size(); ++i) {
                bool const last = (i + 1 == node->children.size());
                if (last) {
                    emit_tree_node(node->children[i].get(), constraints, leaf, depth + 1, pass_label, fail_label);
                } else {
                    auto next_label = MIR_new_label(ctx_);
                    emit_tree_node(node->children[i].get(), constraints, leaf, depth + 1, pass_label, next_label);
                    mark(next_label);
                }
            }
            return;
        }
        throw std::logic_error("Unsupported RETE constraint tree node type");
    }

    struct ResolvedInlineVar {
        bool is_bound = false;
        std::string binding;
        FactTypeLayout const* layout = nullptr;
        int32_t slot_id = -1;
    };

    bool resolve_inline_var(ExpressionDescriptor::Variable const& var, ResolvedInlineVar& out) const {
        if (var.binding.size() <= 1 || var.binding[0] != '$') return false;
        if (var.field == "this") {
            bool const in_bindings = bindings_ && bindings_->find(var.binding) != bindings_->end();
            bool const in_scalar = scalar_fields_ && scalar_fields_->find(var.binding) != scalar_fields_->end();
            if (!in_bindings && !in_scalar) {
                std::string const fname = var.binding.substr(1);
                if (!right_layout_ || !is_simple_layout_field(fname)) return false;
                int32_t const sid = right_layout_->find_slot(fname);
                if (sid < 0) return false;
                out = ResolvedInlineVar{false, {}, right_layout_, sid};
                return true;
            }
            if (in_bindings && in_scalar) {
                auto const& fname = scalar_fields_->at(var.binding);
                auto const* bl = layout_for_binding(var.binding);
                if (!bl || !is_simple_layout_field(fname)) return false;
                int32_t const sid = bl->find_slot(fname);
                if (sid < 0) return false;
                out = ResolvedInlineVar{true, var.binding, bl, sid};
                return true;
            }
            return false;
        }
        if (!bindings_ || bindings_->find(var.binding) == bindings_->end()) return false;
        auto const* bl = layout_for_binding(var.binding);
        if (!bl || !is_simple_layout_field(var.field)) return false;
        int32_t const sid = bl->find_slot(var.field);
        if (sid < 0) return false;
        out = ResolvedInlineVar{true, var.binding, bl, sid};
        return true;
    }

    bool can_inline_f64_expr(ExpressionDescriptor::ScalarAstView const& ast,
                             std::size_t idx,
                             bool& guaranteed_double) const {
        if (idx >= ast.nodes.size() || !ast.variables) return false;
        auto const& node = ast.nodes[idx];
        switch (node.op) {
            case ExpressionDescriptor::ScalarOp::Literal: {
                if (!node.literal) return false;
                if (std::holds_alternative<double>(*node.literal)) {
                    guaranteed_double = true;
                    return true;
                }
                if (std::holds_alternative<int64_t>(*node.literal)
                    || std::holds_alternative<uint64_t>(*node.literal)) {
                    guaranteed_double = false;
                    return true;
                }
                return false;
            }
            case ExpressionDescriptor::ScalarOp::Variable: {
                if (node.argument >= ast.variables->size()) return false;
                ResolvedInlineVar resolved;
                if (!resolve_inline_var((*ast.variables)[node.argument], resolved)) return false;
                guaranteed_double = false;
                return true;
            }
            case ExpressionDescriptor::ScalarOp::Neg:
            case ExpressionDescriptor::ScalarOp::Plus: {
                bool cd = false;
                if (!can_inline_f64_expr(ast, node.left, cd) || !cd) return false;
                guaranteed_double = true;
                return true;
            }
            case ExpressionDescriptor::ScalarOp::Div: {
                bool ld = false;
                bool rd = false;
                if (!can_inline_f64_expr(ast, node.left, ld)
                    || !can_inline_f64_expr(ast, node.right, rd)) return false;
                guaranteed_double = true;
                return true;
            }
            case ExpressionDescriptor::ScalarOp::Add:
            case ExpressionDescriptor::ScalarOp::Sub:
            case ExpressionDescriptor::ScalarOp::Mul: {
                bool ld = false;
                bool rd = false;
                if (!can_inline_f64_expr(ast, node.left, ld)
                    || !can_inline_f64_expr(ast, node.right, rd)) return false;
                if (!ld && !rd) return false;
                guaranteed_double = true;
                return true;
            }
            default:
                return false;
        }
    }

    void emit_inline_f64_expr(ExpressionDescriptor::ScalarAstView const& ast,
                              std::size_t idx,
                              MIR_reg_t dst,
                              MIR_label_t missing_label,
                              MIR_label_t error_label) {
        auto const& node = ast.nodes[idx];
        switch (node.op) {
            case ExpressionDescriptor::ScalarOp::Literal: {
                if (auto const* d = std::get_if<double>(node.literal)) {
                    emit(MIR_DMOV, reg(dst), real(*d));
                } else if (auto const* i = std::get_if<int64_t>(node.literal)) {
                    emit(MIR_DMOV, reg(dst), real(static_cast<double>(*i)));
                } else {
                    emit(MIR_DMOV, reg(dst), real(static_cast<double>(std::get<uint64_t>(*node.literal))));
                }
                return;
            }
            case ExpressionDescriptor::ScalarOp::Variable: {
                ResolvedInlineVar rv;
                if (!resolve_inline_var((*ast.variables)[node.argument], rv)) {
                    throw std::logic_error("Resolved inline var disappeared during codegen");
                }
                MIR_reg_t base_slots = fact_slots_;
                if (rv.is_bound) {
                    if (!emit_resolve_bound(rv.binding, rv.layout, missing_label)) {
                        return;
                    }
                    base_slots = bound_slots_;
                }
                emit(MIR_BF, label(missing_label), reg(base_slots));
                auto is_f64 = MIR_new_label(ctx_);
                auto is_i64 = MIR_new_label(ctx_);
                auto is_u64 = MIR_new_label(ctx_);
                auto done = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(r0_), slot_kind_op(ctx_, base_slots, rv.slot_id));
                emit(MIR_BEQ, label(is_f64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Double)));
                emit(MIR_BEQ, label(is_i64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Int64)));
                emit(MIR_BEQ, label(is_u64), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::UInt64)));
                emit(MIR_BEQ, label(missing_label), reg(r0_), imm(static_cast<int64_t>(ReteSlotKind::Missing)));
                jump(error_label);

                mark(is_f64);
                emit(MIR_DMOV, reg(dst), slot_f64_op(ctx_, base_slots, rv.slot_id));
                jump(done);

                mark(is_i64);
                emit(MIR_MOV, reg(r0_), slot_i64_op(ctx_, base_slots, rv.slot_id));
                emit(MIR_I2D, reg(dst), reg(r0_));
                jump(done);

                mark(is_u64);
                emit(MIR_MOV, reg(r0_), slot_i64_op(ctx_, base_slots, rv.slot_id));
                emit(MIR_UI2D, reg(dst), reg(r0_));
                mark(done);
                return;
            }
            case ExpressionDescriptor::ScalarOp::Plus:
                emit_inline_f64_expr(ast, node.left, dst, missing_label, error_label);
                return;
            case ExpressionDescriptor::ScalarOp::Neg:
                emit_inline_f64_expr(ast, node.left, dst, missing_label, error_label);
                emit(MIR_DNEG, reg(dst), reg(dst));
                return;
            case ExpressionDescriptor::ScalarOp::Add:
            case ExpressionDescriptor::ScalarOp::Sub:
            case ExpressionDescriptor::ScalarOp::Mul:
            case ExpressionDescriptor::ScalarOp::Div: {
                std::string const rname = "pdtmp_" + std::to_string(tmp_dreg_seq_++);
                MIR_reg_t const rhs_reg = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_D, rname.c_str());
                emit_inline_f64_expr(ast, node.left, dst, missing_label, error_label);
                emit_inline_f64_expr(ast, node.right, rhs_reg, missing_label, error_label);
                if (node.op == ExpressionDescriptor::ScalarOp::Add) {
                    emit(MIR_DADD, reg(dst), reg(dst), reg(rhs_reg));
                } else if (node.op == ExpressionDescriptor::ScalarOp::Sub) {
                    emit(MIR_DSUB, reg(dst), reg(dst), reg(rhs_reg));
                } else if (node.op == ExpressionDescriptor::ScalarOp::Mul) {
                    emit(MIR_DMUL, reg(dst), reg(dst), reg(rhs_reg));
                } else {
                    emit(MIR_DBEQ, label(error_label), reg(rhs_reg), real(0.0));
                    emit(MIR_DDIV, reg(dst), reg(dst), reg(rhs_reg));
                }
                return;
            }
            default:
                throw std::logic_error("Unexpected non-inlineable node in PredicateMirCompiler");
        }
    }

    MIR_context_t ctx_;
    ReteHelpers const& helpers_;
    RetePredicateProgram& program_;
    CompiledNetwork const& network_;
    FactTypeLayout const* right_layout_;
    std::map<std::string, int> const* bindings_;
    std::map<std::string, std::string> const* binding_types_;
    std::map<std::string, std::string> const* scalar_fields_;
    bool allow_default_nil_rhs_;
    MIR_item_t function_ = nullptr;
    MIR_reg_t frame_ = 0;
    MIR_reg_t fact_ = 0;
    MIR_reg_t fact_slots_ = 0;
    MIR_reg_t bound_fact_ = 0;
    MIR_reg_t bound_slots_ = 0;
    MIR_reg_t r0_ = 0;
    MIR_reg_t r1_ = 0;
    MIR_reg_t r2_ = 0;
    MIR_reg_t q_ = 0;
    MIR_reg_t d0_ = 0;
    MIR_reg_t d1_ = 0;
    bool active_q_ = false;
    uint32_t tmp_dreg_seq_ = 0;
    MIR_label_t dispatch_label_ = nullptr;
    std::vector<MIR_label_t> continuations_;
};

// =========================================================================
// === LAYOUT DISCOVERY ====================================================
// =========================================================================

void collect_alpha_tree_fields(ReteNode const* node, std::set<std::string>& fields) {
    for (auto const& child_weak : node->get_children()) {
        auto child = child_weak.lock();
        if (!child || child->kind != NodeKind::Alpha) continue;
        auto const* alpha = static_cast<AlphaNode const*>(child.get());
        auto const& c = alpha->get_constraint();
        if (is_simple_layout_field(c.left_field)) {
            fields.insert(c.left_field);
        }
        if (c.right_arith_program) {
            auto ast = c.right_arith_program->inspect_ast();
            if (ast.variables) {
                for (auto const& var : *ast.variables) {
                    if (var.field == "this" && var.binding.size() > 1 && var.binding[0] == '$') {
                        std::string fname = var.binding.substr(1);
                        if (is_simple_layout_field(fname)) {
                            fields.insert(std::move(fname));
                        }
                    }
                }
            }
        }
        collect_alpha_tree_fields(alpha, fields);
    }
}

void collect_constraint_fields(
    std::span<ParsedConstraint const> constraints,
    std::string const& right_fact_type,
    std::map<std::string, std::string> const& binding_types,
    std::map<std::string, std::set<std::string>>& fields_by_type) {
    auto add = [&](std::string const& type, std::string const& field) {
        if (!type.empty() && is_simple_layout_field(field)) {
            fields_by_type[type].insert(field);
        }
    };
    for (auto const& c : constraints) {
        if (c.temporal_constraint) {
            add(right_fact_type, c.temporal_constraint->lhs_field);
            if (auto it = binding_types.find(c.temporal_constraint->rhs_binding_and_field.first);
                it != binding_types.end()) {
                add(it->second, c.temporal_constraint->rhs_binding_and_field.second);
            }
            continue;
        }
        if (c.left_binding) {
            if (auto it = binding_types.find(*c.left_binding); it != binding_types.end()) {
                add(it->second, c.left_field);
            }
        } else {
            add(right_fact_type, c.left_field);
        }
        if (c.right_bound_field) {
            if (auto it = binding_types.find(c.right_bound_field->first); it != binding_types.end()) {
                add(it->second, c.right_bound_field->second);
            }
        }
        if (c.right_arith_program) {
            auto ast = c.right_arith_program->inspect_ast();
            if (ast.variables) {
                for (auto const& var : *ast.variables) {
                    if (var.binding.size() <= 1 || var.binding[0] != '$') continue;
                    if (var.field == "this") {
                        add(right_fact_type, var.binding.substr(1));
                    } else if (auto it = binding_types.find(var.binding); it != binding_types.end()) {
                        add(it->second, var.field);
                    }
                }
            }
        }
    }
}

std::string find_binding_type_at_depth(std::map<std::string, int> const& bindings,
                                       std::map<std::string, std::string> const& binding_types,
                                       int depth) {
    std::string found;
    for (auto const& [name, d] : bindings) {
        if (d != depth) continue;
        auto it = binding_types.find(name);
        if (it == binding_types.end() || it->second.empty()) continue;
        if (found.empty()) {
            found = it->second;
        } else if (found != it->second) {
            return {};
        }
    }
    return found;
}

void service_router_host_request(CompiledAlphaRouter const& router,
                                 ReteRouterFrame& frame,
                                 ReteScratch& scratch) {
    auto const* fact = frame.facts[frame.cur_index];
    switch (static_cast<ReteHostRequest>(frame.request_kind)) {
        case ReteHostRequest::EvalArithRhs: {
            auto const idx = static_cast<std::size_t>(frame.request_index);
            if (idx >= router.arith_exprs.size()) {
                throw std::logic_error("MIR RETE router expression index out of range");
            }
            scratch.slots[1] = rete_detail::evaluate_runtime_expression(
                router.arith_exprs[idx], *fact, nullptr, nullptr, nullptr);
            if (!scratch.slots[1].has_value()) {
                frame.rhs.kind = static_cast<int64_t>(ReteSlotKind::Missing);
                frame.rhs.payload = 0;
                frame.rhs.raw = nullptr;
            } else {
                pack_fact_slot(&*scratch.slots[1], frame.rhs);
            }
            break;
        }
        case ReteHostRequest::MatchCompiledRegex: {
            auto const idx = static_cast<std::size_t>(frame.request_index);
            if (idx >= router.compiled_regexes.size()) {
                throw std::logic_error("MIR RETE router regex index out of range");
            }
            ConstraintValue temp_lhs;
            auto const& lhs_val = fact_slot_to_value(frame.lhs, temp_lhs);
            ScalarTextView const lhs_str(lhs_val);
            if (!lhs_str) {
                frame.flag = 0;
            } else {
                auto const& compiled = router.compiled_regexes[idx];
                bool const matched = std::regex_match(lhs_str->begin(), lhs_str->end(), compiled.pattern);
                frame.flag = (compiled.negate ? !matched : matched) ? 1 : 0;
            }
            break;
        }
        case ReteHostRequest::MatchDynamicRegex: {
            ConstraintValue temp_lhs;
            ConstraintValue temp_rhs;
            auto const& lhs_val = fact_slot_to_value(frame.lhs, temp_lhs);
            auto const& rhs_val = fact_slot_to_value(frame.rhs, temp_rhs);
            ScalarTextView const lhs_str(lhs_val);
            ScalarTextView const rhs_str(rhs_val);
            if (!lhs_str || !rhs_str) {
                frame.flag = 0;
            } else {
                bool const matched = std::regex_match(
                    lhs_str->begin(), lhs_str->end(),
                    std::regex(rhs_str->begin(), rhs_str->end()));
                bool const negate = frame.request_index != 0;
                frame.flag = (negate ? !matched : matched) ? 1 : 0;
            }
            break;
        }
        default:
            throw std::logic_error("Invalid MIR RETE router host request");
    }
}

} // namespace

ReteMirPlan::ReteMirPlan() = default;
ReteMirPlan::~ReteMirPlan() = default;

void ReteMirPlan::build_fact_layouts(CompiledNetwork& network) {
    std::map<std::string, std::set<std::string>> fields_by_type;

    for (auto const& [type, entry] : network.alpha_entry_points) {
        if (!entry) continue;
        auto& set = fields_by_type[type];
        collect_alpha_tree_fields(entry.get(), set);
    }
    for (auto const& [stream, by_type] : network.named_entry_points) {
        (void)stream;
        for (auto const& [type, entry] : by_type) {
            if (!entry) continue;
            auto& set = fields_by_type[type];
            collect_alpha_tree_fields(entry.get(), set);
        }
    }
    for (auto const& node : network.all_nodes) {
        if (!node) continue;
        switch (node->kind) {
            case NodeKind::HashedJoin: {
                auto const& hj = static_cast<HashedJoinNode const&>(*node);
                collect_constraint_fields(
                    hj.join_constraints_, hj.right_fact_type_, hj.binding_to_fact_type_, fields_by_type);
                if (!hj.right_fact_type_.empty() && is_simple_layout_field(hj.right_hash_key_)) {
                    fields_by_type[hj.right_fact_type_].insert(hj.right_hash_key_);
                }
                std::string const left_type = find_binding_type_at_depth(
                    hj.binding_to_token_idx_, hj.binding_to_fact_type_, hj.left_hash_key_.second);
                if (!left_type.empty() && is_simple_layout_field(hj.left_hash_key_.first)) {
                    fields_by_type[left_type].insert(hj.left_hash_key_.first);
                }
                break;
            }
            case NodeKind::CrossProductJoin: {
                auto const& cpj = static_cast<CrossProductJoinNode const&>(*node);
                collect_constraint_fields(
                    cpj.join_constraints_, cpj.right_fact_type_, cpj.binding_to_fact_type_, fields_by_type);
                break;
            }
            case NodeKind::Not:
            case NodeKind::Exists: {
                auto const& bc = static_cast<BetaConditionNode const&>(*node);
                collect_constraint_fields(
                    bc.join_constraints, bc.right_fact_type_, bc.binding_to_fact_type_, fields_by_type);
                if (bc.left_hash_key_) {
                    if (!bc.right_fact_type_.empty() && is_simple_layout_field(bc.right_hash_key_)) {
                        fields_by_type[bc.right_fact_type_].insert(bc.right_hash_key_);
                    }
                    std::string const left_type = find_binding_type_at_depth(
                        bc.binding_to_token_idx, bc.binding_to_fact_type_, bc.left_hash_key_->second);
                    if (!left_type.empty() && is_simple_layout_field(bc.left_hash_key_->first)) {
                        fields_by_type[left_type].insert(bc.left_hash_key_->first);
                    }
                }
                break;
            }
            case NodeKind::Accumulate: {
                auto const& acc = static_cast<AccumulateNode const&>(*node);
                collect_constraint_fields(
                    acc.join_constraints, acc.source_fact_type_, acc.binding_to_fact_type_, fields_by_type);
                collect_constraint_fields(
                    acc.result_constraints, acc.result_fact_type, acc.binding_to_fact_type_, fields_by_type);
                break;
            }
            case NodeKind::Unnest: {
                auto const& un = static_cast<UnnestNode const&>(*node);
                collect_constraint_fields(
                    un.constraints_, un.target_fact_type_, un.binding_to_fact_type_, fields_by_type);
                break;
            }
            default:
                break;
        }
    }

    network.fact_layouts.clear();
    network.fact_type_to_layout.clear();
    network.fact_layouts.reserve(fields_by_type.size());

    for (auto const& [type_name, field_set] : fields_by_type) {
        FactTypeLayout layout;
        layout.type_name = type_name;
        layout.type_id = static_cast<uint32_t>(network.fact_layouts.size());
        layout.fields.reserve(field_set.size());
        for (auto const& field : field_set) {
            layout.fields.push_back(StringInterner::instance().intern(field));
        }
        std::sort(layout.fields.begin(), layout.fields.end());
        network.fact_type_to_layout[type_name] = layout.type_id;
        network.fact_layouts.push_back(std::move(layout));
    }
}

std::unique_ptr<ReteMirPlan> ReteMirPlan::compile(CompiledNetwork& network) {
    auto plan = std::unique_ptr<ReteMirPlan>(new ReteMirPlan());

    // Step 1: Build immutable flat FactTypeLayouts for all types in this KB.
    build_fact_layouts(network);

    // Reset alpha exit slot count; exits are densely assigned below.
    network.mem_slot_counts.alpha = 0;

    struct PendingRouter {
        CompiledAlphaRouter* router;
        MIR_item_t func;
    };
    struct PendingPredicate {
        RetePredicateProgram* program;
        MIR_item_t func;
    };
    std::vector<PendingRouter> pending_routers;
    std::vector<PendingPredicate> pending_predicates;

    plan->mir_state_ = std::make_unique<MirState>();
    MIR_context_t ctx = plan->mir_state_->context;
    MIR_module_t module = MIR_new_module(ctx, "rulesforge_rete");
    ReteHelpers helpers(ctx);

    // Step 2: Compile one fused MIR Alpha router per EntryPointNode.
    std::unordered_set<ReteNode const*> const beta_root_set(
        network.beta_root_nodes.begin(), network.beta_root_nodes.end());
    std::unordered_set<ReteNode const*> bypassed_roots;

    auto compile_entry = [&](std::string const& type, std::shared_ptr<ReteNode> const& entry_ptr) {
        if (!entry_ptr || entry_ptr->kind != NodeKind::EntryPoint) return;
        auto& entry = static_cast<EntryPointNode&>(*entry_ptr);
        entry.alpha_router_ = CompiledAlphaRouter{};
        entry.alpha_router_.layout = network.layout_for_type(type);
        AlphaRouterMirCompiler compiler(
            ctx, helpers, "rete_router_" + std::to_string(entry.id), entry.alpha_router_, network);
        pending_routers.push_back({
            &entry.alpha_router_,
            compiler.compile(entry, beta_root_set, bypassed_roots),
        });
    };

    for (auto const& [type, entry_ptr] : network.alpha_entry_points) {
        compile_entry(type, entry_ptr);
    }
    for (auto const& [stream, by_type] : network.named_entry_points) {
        (void)stream;
        for (auto const& [type, entry_ptr] : by_type) {
            compile_entry(type, entry_ptr);
        }
    }

    if (!bypassed_roots.empty()) {
        std::erase_if(network.beta_root_nodes, [&](ReteNode* root) {
            return bypassed_roots.count(root) > 0;
        });
    }

    // Step 3: Compile direct-slot MIR kernels for Beta / Accumulate / Unnest nodes + hash key slots.
    for (auto const& node : network.all_nodes) {
        if (!node) continue;
        switch (node->kind) {
            case NodeKind::HashedJoin: {
                auto& hj = static_cast<HashedJoinNode&>(*node);
                if (auto const* rl = hj.right_fact_type_.empty() ? nullptr : network.layout_for_type(hj.right_fact_type_)) {
                    if (is_simple_layout_field(hj.right_hash_key_)) {
                        hj.right_hash_slot_ = rl->find_slot(hj.right_hash_key_);
                    }
                }
                std::string const lt = find_binding_type_at_depth(
                    hj.binding_to_token_idx_, hj.binding_to_fact_type_, hj.left_hash_key_.second);
                if (auto const* ll = lt.empty() ? nullptr : network.layout_for_type(lt)) {
                    if (is_simple_layout_field(hj.left_hash_key_.first)) {
                        hj.left_hash_slot_ = ll->find_slot(hj.left_hash_key_.first);
                    }
                }
                PredicateMirCompiler compiler(
                    ctx, helpers, "rete_join_" + std::to_string(hj.id), hj.join_program_,
                    network, hj.right_fact_type_, &hj.binding_to_token_idx_,
                    &hj.binding_to_fact_type_, &hj.scalar_binding_to_field_, false);
                pending_predicates.push_back({&hj.join_program_, compiler.compile_flat(hj.join_constraints_)});
                break;
            }
            case NodeKind::CrossProductJoin: {
                auto& cpj = static_cast<CrossProductJoinNode&>(*node);
                if (cpj.join_constraints_.empty()) {
                    break; // Unconstrained root/cross-product join needs zero MIR codegen.
                }
                PredicateMirCompiler compiler(
                    ctx, helpers, "rete_join_" + std::to_string(cpj.id), cpj.join_program_,
                    network, cpj.right_fact_type_, &cpj.binding_to_token_idx_,
                    &cpj.binding_to_fact_type_, &cpj.scalar_binding_to_field_, false);
                pending_predicates.push_back({&cpj.join_program_, compiler.compile_flat(cpj.join_constraints_)});
                break;
            }
            case NodeKind::Not:
            case NodeKind::Exists: {
                auto& bc = static_cast<BetaConditionNode&>(*node);
                if (bc.left_hash_key_) {
                    if (auto const* rl = bc.right_fact_type_.empty() ? nullptr : network.layout_for_type(bc.right_fact_type_)) {
                        if (is_simple_layout_field(bc.right_hash_key_)) {
                            bc.right_hash_slot_ = rl->find_slot(bc.right_hash_key_);
                        }
                    }
                    std::string const lt = find_binding_type_at_depth(
                        bc.binding_to_token_idx, bc.binding_to_fact_type_, bc.left_hash_key_->second);
                    if (auto const* ll = lt.empty() ? nullptr : network.layout_for_type(lt)) {
                        if (is_simple_layout_field(bc.left_hash_key_->first)) {
                            bc.left_hash_slot_ = ll->find_slot(bc.left_hash_key_->first);
                        }
                    }
                }
                PredicateMirCompiler compiler(
                    ctx, helpers, "rete_cond_" + std::to_string(bc.id), bc.join_program_,
                    network, bc.right_fact_type_, &bc.binding_to_token_idx,
                    &bc.binding_to_fact_type_, &bc.scalar_binding_to_field, false);
                pending_predicates.push_back({&bc.join_program_, compiler.compile_flat(bc.join_constraints)});
                break;
            }
            case NodeKind::Accumulate: {
                auto& acc = static_cast<AccumulateNode&>(*node);
                {
                    PredicateMirCompiler src_compiler(
                        ctx, helpers, "rete_acc_src_" + std::to_string(acc.id), acc.source_program_,
                        network, acc.source_fact_type_, &acc.binding_to_token_idx,
                        &acc.binding_to_fact_type_, &acc.scalar_binding_fields,
                        acc.source_root != nullptr);
                    pending_predicates.push_back({
                        &acc.source_program_,
                        src_compiler.compile_tree(acc.source_root.get(), acc.join_constraints),
                    });
                }
                {
                    PredicateMirCompiler res_compiler(
                        ctx, helpers, "rete_acc_res_" + std::to_string(acc.id), acc.result_program_,
                        network, acc.result_fact_type, &acc.binding_to_token_idx,
                        &acc.binding_to_fact_type_, &acc.scalar_binding_fields, true);
                    pending_predicates.push_back({
                        &acc.result_program_,
                        res_compiler.compile_tree(acc.result_root.get(), acc.result_constraints),
                    });
                }
                break;
            }
            case NodeKind::Unnest: {
                auto& unnest = static_cast<UnnestNode&>(*node);
                PredicateMirCompiler compiler(
                    ctx, helpers, "rete_unnest_" + std::to_string(unnest.id), unnest.unnest_program_,
                    network, unnest.target_fact_type_, &unnest.binding_to_token_idx,
                    &unnest.binding_to_fact_type_, nullptr, true);
                pending_predicates.push_back({&unnest.unnest_program_, compiler.compile_flat(unnest.constraints_)});
                break;
            }
            default:
                break;
        }
    }

    MIR_finish_module(ctx);
    if (pending_routers.empty() && pending_predicates.empty()) {
        plan->mir_state_.reset();
        return plan;
    }

    MIR_load_module(ctx, module);
    MIR_gen_init(ctx);
    MIR_gen_set_optimize_level(ctx, 1);
    plan->mir_state_->generator = true;
    MIR_link(ctx, MIR_set_gen_interface, nullptr);

    for (auto const& item : pending_routers) {
        void* native_entry = MIR_gen(ctx, item.func);
        if (!native_entry) {
            throw std::runtime_error("MIR failed to generate RETE alpha router function");
        }
        item.router->entry = reinterpret_cast<ReteRouterEntry>(native_entry);
    }
    for (auto const& item : pending_predicates) {
        void* native_entry = MIR_gen(ctx, item.func);
        if (!native_entry) {
            throw std::runtime_error("MIR failed to generate RETE predicate function");
        }
        item.program->entry = reinterpret_cast<ReteMirEntry>(native_entry);
    }

    return plan;
}

// =========================================================================
// === FUSED ALPHA ROUTER RUNTIME DISPATCH =================================
// =========================================================================

void dispatch_alpha_router_single(CompiledAlphaRouter const& router,
                                  StatefulSession& session,
                                  Fact* fact,
                                  FactSlot const* slots,
                                  PropagationType p_type,
                                  bool deferred) {
    if (!fact || router.exits.empty()) return;
    if (!router.entry) {
        throw std::runtime_error("RETE MIR alpha router is not compiled");
    }

    auto& alpha_mems = session.net_mem().alpha;

    if (p_type == PropagationType::RETRACT) {
        for (auto const& exit : router.exits) {
            if (alpha_mems[exit.exit_slot].test_and_clear(fact->id)) {
                for (auto* term : exit.direct_terminals) {
                    term->right_activate_direct(session, fact, PropagationType::RETRACT);
                }
                for (auto* child : exit.beta_children) {
                    child->right_activate(session, fact, PropagationType::RETRACT);
                }
            }
        }
        return;
    }

    if (!slots && router.layout != nullptr) {
        slots = session.sync_fact_slots(*fact);
    }
    rete_detail::g_alpha_checks.fetch_add(1, std::memory_order_relaxed);

    Fact const* fact_arr[1] = {fact};
    FactSlot const* slot_arr[1] = {slots};
    std::array<int64_t, 256> hits_buf{};
    ReteScratch scratch;

    ReteRouterFrame frame{};
    frame.fact_slots = slot_arr;
    frame.facts = fact_arr;
    frame.out_hits = hits_buf.data();
    frame.scratch = &scratch;
    frame.fact_count = 1;
    frame.hit_capacity = static_cast<int64_t>(hits_buf.size());

    if (p_type == PropagationType::ASSERT) {
        auto flush_assert = [&]() {
            for (int64_t h = 0; h < frame.hit_count; ++h) {
                auto const exit_idx = static_cast<std::size_t>(static_cast<uint64_t>(hits_buf[h]) >> 32);
                auto const& exit = router.exits[exit_idx];
                alpha_mems[exit.exit_slot].set(fact->id);
                if (deferred) {
                    for (auto* term : exit.direct_terminals) {
                        term->right_activate_direct_deferred(session, fact, PropagationType::ASSERT);
                    }
                    for (auto* child : exit.beta_children) {
                        child->right_activate_deferred(session, fact, PropagationType::ASSERT);
                    }
                } else {
                    for (auto* term : exit.direct_terminals) {
                        term->right_activate_direct(session, fact, PropagationType::ASSERT);
                    }
                    for (auto* child : exit.beta_children) {
                        child->right_activate(session, fact, PropagationType::ASSERT);
                    }
                }
            }
            frame.hit_count = 0;
        };
        for (;;) {
            auto const status = static_cast<ReteMirStatus>(router.entry(&frame));
            if (status == ReteMirStatus::True || status == ReteMirStatus::False) {
                flush_assert();
                return;
            }
            if (status == ReteMirStatus::FlushHits) {
                flush_assert();
                continue;
            }
            if (status == ReteMirStatus::HostRequest) {
                service_router_host_request(router, frame, scratch);
                continue;
            }
            throw std::logic_error("Invalid MIR RETE router status");
        }
    }

    // MODIFY: collect passing exits and diff against FlatFactBitset.
    std::vector<uint8_t> now_passing(router.exits.size(), 0);
    auto record_modify_hits = [&]() {
        for (int64_t h = 0; h < frame.hit_count; ++h) {
            auto const exit_idx = static_cast<std::size_t>(static_cast<uint64_t>(hits_buf[h]) >> 32);
            now_passing[exit_idx] = 1;
        }
        frame.hit_count = 0;
    };
    for (;;) {
        auto const status = static_cast<ReteMirStatus>(router.entry(&frame));
        if (status == ReteMirStatus::True || status == ReteMirStatus::False) {
            record_modify_hits();
            break;
        }
        if (status == ReteMirStatus::FlushHits) {
            record_modify_hits();
            continue;
        }
        if (status == ReteMirStatus::HostRequest) {
            service_router_host_request(router, frame, scratch);
            continue;
        }
        throw std::logic_error("Invalid MIR RETE router status");
    }

    for (std::size_t i = 0; i < router.exits.size(); ++i) {
        auto const& exit = router.exits[i];
        auto& bits = alpha_mems[exit.exit_slot];
        bool const was = bits.test(fact->id);
        bool const now = now_passing[i] != 0;
        if (was && !now) {
            bits.test_and_clear(fact->id);
            for (auto* term : exit.direct_terminals) {
                term->right_activate_direct(session, fact, PropagationType::RETRACT);
            }
            for (auto* child : exit.beta_children) {
                child->right_activate(session, fact, PropagationType::RETRACT);
            }
        } else if (!was && now) {
            bits.set(fact->id);
            for (auto* term : exit.direct_terminals) {
                term->right_activate_direct(session, fact, PropagationType::ASSERT);
            }
            for (auto* child : exit.beta_children) {
                child->right_activate(session, fact, PropagationType::ASSERT);
            }
        } else if (was && now) {
            for (auto* term : exit.direct_terminals) {
                term->right_activate_direct(session, fact, PropagationType::MODIFY);
            }
            for (auto* child : exit.beta_children) {
                child->right_activate(session, fact, PropagationType::MODIFY);
            }
        }
    }
}

void dispatch_alpha_router_batch(CompiledAlphaRouter const& router,
                                 StatefulSession& session,
                                 std::vector<Fact*>& facts,
                                 std::vector<FactSlot const*> const& fact_slots,
                                 PropagationType p_type,
                                 bool deferred) {
    if (facts.empty() || router.exits.empty()) return;
    if (!router.entry) {
        throw std::runtime_error("RETE MIR alpha router is not compiled");
    }
    if (p_type != PropagationType::ASSERT) {
        for (std::size_t i = 0; i < facts.size(); ++i) {
            dispatch_alpha_router_single(
                router, session, facts[i],
                i < fact_slots.size() ? fact_slots[i] : nullptr,
                p_type, deferred);
        }
        return;
    }

    rete_detail::g_alpha_checks.fetch_add(facts.size(), std::memory_order_relaxed);
    auto& alpha_mems = session.net_mem().alpha;

    std::array<int64_t, kRouterHitBufferCapacity> hits_buf{};
    ReteScratch scratch;

    ReteRouterFrame frame{};
    frame.fact_slots = fact_slots.data();
    frame.facts = const_cast<Fact const* const*>(facts.data());
    frame.out_hits = hits_buf.data();
    frame.scratch = &scratch;
    frame.fact_count = static_cast<int64_t>(facts.size());
    frame.hit_capacity = kRouterHitBufferCapacity;

    // Fast path: single exit (most rule packs).
    if (router.exits.size() == 1) {
        auto const& exit = router.exits[0];
        auto& bits = alpha_mems[exit.exit_slot];
        std::vector<Fact*> survivors;
        survivors.reserve(facts.size());

        auto drain = [&]() {
            for (int64_t h = 0; h < frame.hit_count; ++h) {
                auto const fact_idx = static_cast<std::size_t>(static_cast<uint64_t>(hits_buf[h]) & 0xFFFFFFFFULL);
                Fact* f = facts[fact_idx];
                bits.set(f->id);
                survivors.push_back(f);
            }
            frame.hit_count = 0;
        };

        for (;;) {
            auto const status = static_cast<ReteMirStatus>(router.entry(&frame));
            if (status == ReteMirStatus::True || status == ReteMirStatus::False) {
                drain();
                break;
            }
            if (status == ReteMirStatus::FlushHits) {
                drain();
                continue;
            }
            if (status == ReteMirStatus::HostRequest) {
                service_router_host_request(router, frame, scratch);
                continue;
            }
            throw std::logic_error("Invalid MIR RETE router status");
        }

        if (survivors.empty()) return;
        if (deferred) {
            for (auto* term : exit.direct_terminals) {
                term->right_activate_direct_batch_deferred(session, survivors, PropagationType::ASSERT);
            }
            for (auto* child : exit.beta_children) {
                child->right_activate_batch_deferred(session, survivors, PropagationType::ASSERT);
            }
        } else {
            for (auto* term : exit.direct_terminals) {
                term->right_activate_direct_batch(session, survivors);
            }
            for (auto* child : exit.beta_children) {
                child->right_activate_batch(session, survivors, PropagationType::ASSERT);
            }
        }
        return;
    }

    // Multi-exit path (e.g., 10 / 50 / 100 / 500 / 1000 rules sharing one fact type).
    // Flat CSR scatter avoids N per-exit std::vector heap allocations per batch.
    std::size_t const num_exits = router.exits.size();
    std::vector<uint32_t> counts(num_exits, 0);
    std::vector<int64_t> all_hits;
    bool overflowed = false;

    auto accumulate_chunk = [&]() {
        for (int64_t h = 0; h < frame.hit_count; ++h) {
            uint64_t const packed = static_cast<uint64_t>(hits_buf[h]);
            auto const exit_idx = static_cast<std::size_t>(packed >> 32);
            ++counts[exit_idx];
        }
        if (overflowed) {
            all_hits.insert(all_hits.end(), hits_buf.data(), hits_buf.data() + frame.hit_count);
            frame.hit_count = 0;
        }
    };

    for (;;) {
        auto const status = static_cast<ReteMirStatus>(router.entry(&frame));
        if (status == ReteMirStatus::True || status == ReteMirStatus::False) {
            accumulate_chunk();
            break;
        }
        if (status == ReteMirStatus::FlushHits) {
            if (!overflowed) {
                all_hits.reserve(static_cast<std::size_t>(frame.hit_count) * 2);
                overflowed = true;
            }
            accumulate_chunk();
            continue;
        }
        if (status == ReteMirStatus::HostRequest) {
            service_router_host_request(router, frame, scratch);
            continue;
        }
        throw std::logic_error("Invalid MIR RETE router status");
    }

    int64_t const* hits_data = overflowed ? all_hits.data() : hits_buf.data();
    std::size_t const total_hits = overflowed ? all_hits.size() : static_cast<std::size_t>(frame.hit_count);
    if (total_hits == 0) return;

    std::vector<uint32_t> offsets(num_exits + 1, 0);
    for (std::size_t i = 0; i < num_exits; ++i) {
        offsets[i + 1] = offsets[i] + counts[i];
    }
    std::vector<uint32_t> write_pos = offsets;
    std::vector<Fact*> flat_facts(total_hits);

    for (std::size_t h = 0; h < total_hits; ++h) {
        uint64_t const packed = static_cast<uint64_t>(hits_data[h]);
        auto const exit_idx = static_cast<std::size_t>(packed >> 32);
        auto const fact_idx = static_cast<std::size_t>(packed & 0xFFFFFFFFULL);
        Fact* f = facts[fact_idx];
        alpha_mems[router.exits[exit_idx].exit_slot].set(f->id);
        flat_facts[write_pos[exit_idx]++] = f;
    }

    std::vector<Fact*> slice;
    for (std::size_t i = 0; i < num_exits; ++i) {
        uint32_t const begin = offsets[i];
        uint32_t const end = offsets[i + 1];
        if (begin == end) continue;
        auto const& exit = router.exits[i];
        std::span<Fact* const> const exit_span(flat_facts.data() + begin, end - begin);
        if (deferred) {
            for (auto* term : exit.direct_terminals) {
                term->right_activate_direct_batch_deferred(session, exit_span, PropagationType::ASSERT);
            }
            if (!exit.beta_children.empty()) {
                slice.assign(exit_span.begin(), exit_span.end());
                for (auto* child : exit.beta_children) {
                    child->right_activate_batch_deferred(session, slice, PropagationType::ASSERT);
                }
            }
        } else {
            for (auto* term : exit.direct_terminals) {
                term->right_activate_direct_batch(session, exit_span);
            }
            if (!exit.beta_children.empty()) {
                slice.assign(exit_span.begin(), exit_span.end());
                for (auto* child : exit.beta_children) {
                    child->right_activate_batch(session, slice, PropagationType::ASSERT);
                }
            }
        }
    }
}

// =========================================================================
// === BETA / ACCUMULATE / UNNEST PREDICATE EXECUTION ======================
// =========================================================================

bool execute_rete_predicate_with_scratch(RetePredicateProgram const& program,
                                         Fact const& fact,
                                         FactSlot const* fact_slots,
                                         Token const* token,
                                         FactSlotStore const* slot_store) {
    if (!program.entry) {
        throw std::runtime_error("RETE MIR predicate is not compiled");
    }
    ReteScratch scratch;
    ReteMirFrame frame{};
    frame.fact = &fact;
    frame.fact_slots = fact_slots;
    frame.token = token;
    frame.slot_store = slot_store;
    frame.scratch = &scratch;
    return program.entry(&frame) != 0;
}

bool execute_rete_predicate_with_host(RetePredicateProgram const& program,
                                      Fact const& fact,
                                      FactSlot const* fact_slots,
                                      Token const* token,
                                      FactSlotStore const* slot_store) {
    if (!program.entry) {
        throw std::runtime_error("RETE MIR predicate is not compiled");
    }
    ReteScratch scratch;
    ReteMirFrame frame{};
    frame.fact = &fact;
    frame.fact_slots = fact_slots;
    frame.token = token;
    frame.slot_store = slot_store;
    frame.scratch = &scratch;

    for (;;) {
        auto const status = static_cast<ReteMirStatus>(program.entry(&frame));
        if (status == ReteMirStatus::False) {
            return false;
        }
        if (status == ReteMirStatus::True) {
            return true;
        }
        if (status != ReteMirStatus::HostRequest) {
            throw std::logic_error("Invalid MIR RETE predicate status");
        }

        switch (static_cast<ReteHostRequest>(frame.request_kind)) {
            case ReteHostRequest::EvalArithRhs: {
                auto const idx = static_cast<std::size_t>(frame.request_index);
                if (idx >= program.arith_exprs.size()) {
                    throw std::logic_error("MIR RETE expression index out of range");
                }
                scratch.slots[1] = rete_detail::evaluate_runtime_expression(
                    program.arith_exprs[idx], fact, token, program.bindings, program.scalar_fields);
                if (!scratch.slots[1].has_value()) {
                    frame.rhs.kind = static_cast<int64_t>(ReteSlotKind::Missing);
                    frame.rhs.payload = 0;
                    frame.rhs.raw = nullptr;
                } else {
                    pack_fact_slot(&*scratch.slots[1], frame.rhs);
                }
                break;
            }
            case ReteHostRequest::MatchCompiledRegex: {
                auto const idx = static_cast<std::size_t>(frame.request_index);
                if (idx >= program.compiled_regexes.size()) {
                    throw std::logic_error("MIR RETE regex index out of range");
                }
                ConstraintValue temp_lhs;
                auto const& lhs_val = fact_slot_to_value(frame.lhs, temp_lhs);
                ScalarTextView const lhs_str(lhs_val);
                if (!lhs_str) {
                    frame.flag = 0;
                } else {
                    auto const& compiled = program.compiled_regexes[idx];
                    bool const matched = std::regex_match(lhs_str->begin(), lhs_str->end(), compiled.pattern);
                    frame.flag = (compiled.negate ? !matched : matched) ? 1 : 0;
                }
                break;
            }
            case ReteHostRequest::MatchDynamicRegex: {
                ConstraintValue temp_lhs;
                ConstraintValue temp_rhs;
                auto const& lhs_val = fact_slot_to_value(frame.lhs, temp_lhs);
                auto const& rhs_val = fact_slot_to_value(frame.rhs, temp_rhs);
                ScalarTextView const lhs_str(lhs_val);
                ScalarTextView const rhs_str(rhs_val);
                if (!lhs_str || !rhs_str) {
                    frame.flag = 0;
                } else {
                    bool const matched = std::regex_match(
                        lhs_str->begin(), lhs_str->end(),
                        std::regex(rhs_str->begin(), rhs_str->end()));
                    bool const negate = frame.request_index != 0;
                    frame.flag = (negate ? !matched : matched) ? 1 : 0;
                }
                break;
            }
            default:
                throw std::logic_error("Invalid MIR RETE host request");
        }
    }
}

} // namespace rulesforge
