#include "rete/compiler/rete_mir_plan.hpp"

#include "diagnostics/rete_counters.hpp"
#include "expression_descriptor.hpp"
#include "rete/compiler/compiled_network.hpp"
#include "rete/detail/evaluation.hpp"
#include "runtime/stateful_session.hpp"
#include "text/rfl_strings.hpp"
#include "text/scalar_text.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rulesforge {
namespace {

constexpr std::size_t kMaxConstraintTreeDepth = 64;
constexpr std::size_t kMaxInlineInListSize = 16;

struct ReteScratch {
    std::optional<ConstraintValue> slots[2];
};

inline ConstraintValue const& slot_to_value(FactSlot const& slot,
                                            ConstraintValue& temp) noexcept {
    if (slot.raw != nullptr) {
        return *static_cast<ConstraintValue const*>(slot.raw);
    }
    switch (static_cast<ReteSlotKind>(slot.kind)) {
        case ReteSlotKind::Int64:
            temp = slot.payload;
            return temp;
        case ReteSlotKind::UInt64:
            temp = std::bit_cast<uint64_t>(slot.payload);
            return temp;
        case ReteSlotKind::Double:
            temp = std::bit_cast<double>(slot.payload);
            return temp;
        case ReteSlotKind::Bool:
            temp = (slot.payload != 0);
            return temp;
        default:
            temp = NilValue{};
            return temp;
    }
}

inline bool is_complex_field_path(std::string_view name) noexcept {
    return name.find('.') != std::string_view::npos || name.find('[') != std::string_view::npos;
}

inline bool is_simple_layout_field(std::string_view name) noexcept {
    return !name.empty() && name != "this" && !is_complex_field_path(name);
}

inline bool is_ordered_compare(CompareOp op) noexcept {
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

inline bool is_safe_int_bound(int64_t v) noexcept {
    return v > (std::numeric_limits<int64_t>::min() + 2)
        && v < (std::numeric_limits<int64_t>::max() - 2);
}

template <typename T>
inline bool eval_ordered(CompareOp op, T a, T b) noexcept {
    switch (op) {
        case CompareOp::EQ: return a == b;
        case CompareOp::NE: return a != b;
        case CompareOp::GT: return a > b;
        case CompareOp::LT: return a < b;
        case CompareOp::GE: return a >= b;
        case CompareOp::LE: return a <= b;
        default: return false;
    }
}

inline bool slot_to_floor_i64(FactSlot const& slot,
                              int64_t& out_q,
                              bool require_exact) noexcept {
    if (slot.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
        out_q = slot.payload;
        return true;
    }
    if (slot.kind == static_cast<int64_t>(ReteSlotKind::UInt64)) {
        uint64_t const u = static_cast<uint64_t>(slot.payload);
        if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            out_q = static_cast<int64_t>(u);
            return true;
        }
        if (require_exact) return false;
        out_q = std::numeric_limits<int64_t>::max();
        return true;
    }
    if (slot.kind == static_cast<int64_t>(ReteSlotKind::Double)) {
        double const d = std::bit_cast<double>(slot.payload);
        if (std::isnan(d)) return false;
        if (d < -9223372036854775808.0) {
            if (require_exact) return false;
            out_q = std::numeric_limits<int64_t>::min();
            return true;
        }
        if (d >= 9223372036854775808.0) {
            if (require_exact) return false;
            out_q = std::numeric_limits<int64_t>::max();
            return true;
        }
        double const fl = std::floor(d);
        if (require_exact && fl < d) return false;
        out_q = static_cast<int64_t>(fl);
        return true;
    }
    return false;
}

inline bool read_native_into_slot(FieldDescriptor const& fd,
                                  Fact const& fact,
                                  std::optional<ConstraintValue>& scratch_slot,
                                  FactSlot& out) noexcept {
    void const* payload = fact.native_payload;
    if (!payload || !fd.is_native_inline || !fact.is_field_present(fd.index)) return false;
    auto const* ptr = static_cast<uint8_t const*>(payload) + fd.byte_offset;
    switch (fd.cmeta_kind) {
        case CMETA_DATA_SINT: {
            int64_t v = 0;
            if (fd.bit_width == 8) { int8_t t; std::memcpy(&t, ptr, 1); v = t; }
            else if (fd.bit_width == 16) { int16_t t; std::memcpy(&t, ptr, 2); v = t; }
            else if (fd.bit_width == 32) { int32_t t; std::memcpy(&t, ptr, 4); v = t; }
            else { std::memcpy(&v, ptr, 8); }
            out.kind = static_cast<int64_t>(ReteSlotKind::Int64);
            out.payload = v;
            out.raw = nullptr;
            return true;
        }
        case CMETA_DATA_UINT: {
            if (fd.bit_width == 64) {
                uint64_t v = 0;
                std::memcpy(&v, ptr, 8);
                out.kind = static_cast<int64_t>(ReteSlotKind::UInt64);
                out.payload = std::bit_cast<int64_t>(v);
                out.raw = nullptr;
                return true;
            }
            int64_t v = 0;
            if (fd.bit_width == 8) { uint8_t t; std::memcpy(&t, ptr, 1); v = t; }
            else if (fd.bit_width == 16) { uint16_t t; std::memcpy(&t, ptr, 2); v = t; }
            else { uint32_t t; std::memcpy(&t, ptr, 4); v = t; }
            out.kind = static_cast<int64_t>(ReteSlotKind::Int64);
            out.payload = v;
            out.raw = nullptr;
            return true;
        }
        case CMETA_DATA_FLOAT: {
            double v = 0.0;
            if (fd.bit_width == 32) { float t; std::memcpy(&t, ptr, 4); v = t; }
            else { std::memcpy(&v, ptr, 8); }
            out.kind = static_cast<int64_t>(ReteSlotKind::Double);
            out.payload = std::bit_cast<int64_t>(v);
            out.raw = nullptr;
            return true;
        }
        case CMETA_DATA_BOOL: {
            bool v = false;
            std::memcpy(&v, ptr, sizeof(bool));
            out.kind = static_cast<int64_t>(ReteSlotKind::Bool);
            out.payload = v ? 1 : 0;
            out.raw = nullptr;
            return true;
        }
        default: {
            scratch_slot = TypeCatalog::read_field(fd, payload);
            if (!scratch_slot.has_value()) return false;
            pack_fact_slot(&*scratch_slot, out);
            return true;
        }
    }
}

inline bool load_field(CompiledFieldRef const& ref,
                       Fact const* cur_fact,
                       FactSlot const* cur_slots,
                       Token const* token,
                       FactSlotStore const* slot_store,
                       std::optional<ConstraintValue>& scratch_slot,
                       FactSlot& out) noexcept {
    Fact const* target_fact = cur_fact;
    FactSlot const* target_slots = cur_slots;
    if (ref.token_depth >= 0) {
        target_fact = rete_detail::resolve_lhs_fact(token, ref.token_depth);
        if (!target_fact) return false;
        target_slots = (ref.source == FieldSource::DirectSlot && slot_store)
            ? slot_store->find(target_fact)
            : nullptr;
    }
    if (!target_fact) return false;

    switch (ref.source) {
        case FieldSource::DirectSlot:
            if (ref.native_field != nullptr && target_fact->is_native_backed() &&
                target_fact->fields.empty()) {
                return read_native_into_slot(
                    *ref.native_field, *target_fact, scratch_slot, out);
            }
            if (target_slots != nullptr) {
                out = target_slots[ref.slot_id];
                return out.kind != static_cast<int64_t>(ReteSlotKind::Missing);
            }
            if (ref.native_field != nullptr && target_fact->is_native_backed()) {
                return read_native_into_slot(
                    *ref.native_field, *target_fact, scratch_slot, out);
            }
            [[fallthrough]];
        case FieldSource::SimpleKey: {
            rete_detail::g_field_lookups.fetch_add(1, std::memory_order_relaxed);
            auto it = target_fact->fields.find(ref.key);
            if (it != target_fact->fields.end()) {
                pack_fact_slot(&it->second, out);
                return true;
            }
            if (target_fact->is_native_backed()) {
                scratch_slot = target_fact->read_native_field(ref.key);
                if (!scratch_slot.has_value()) return false;
                pack_fact_slot(&*scratch_slot, out);
                return true;
            }
            return false;
        }
        case FieldSource::FactId:
            out.kind = static_cast<int64_t>(ReteSlotKind::Int64);
            out.payload = target_fact->id;
            out.raw = nullptr;
            return true;
        case FieldSource::ComplexPath: {
            rete_detail::g_field_lookups.fetch_add(1, std::memory_order_relaxed);
            scratch_slot = target_fact->get_field(*ref.path);
            if (!scratch_slot.has_value()) return false;
            pack_fact_slot(&*scratch_slot, out);
            return true;
        }
    }
    return false;
}

inline bool eval_compare_slots(CompareOp op, FactSlot const& lhs, FactSlot const& rhs) {
    if (op == CompareOp::Matches || op == CompareOp::NotMatches) {
        ConstraintValue tmp_l, tmp_r;
        auto const& lv = slot_to_value(lhs, tmp_l);
        auto const& rv = slot_to_value(rhs, tmp_r);
        ScalarTextView const ls(lv);
        ScalarTextView const rs(rv);
        if (!ls || !rs) return false;
        bool const matched = std::regex_match(ls->begin(), ls->end(), std::regex(rs->begin(), rs->end()));
        return op == CompareOp::NotMatches ? !matched : matched;
    }
    if (is_ordered_compare(op) && lhs.kind == rhs.kind) {
        if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
            return eval_ordered(op, lhs.payload, rhs.payload);
        }
        if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Double)) {
            return eval_ordered(op, std::bit_cast<double>(lhs.payload), std::bit_cast<double>(rhs.payload));
        }
        if (lhs.kind == static_cast<int64_t>(ReteSlotKind::UInt64)) {
            return eval_ordered(op, static_cast<uint64_t>(lhs.payload), static_cast<uint64_t>(rhs.payload));
        }
    }
    ConstraintValue tmp_l, tmp_r;
    return rete_detail::evaluate_compare(op, slot_to_value(lhs, tmp_l), slot_to_value(rhs, tmp_r));
}

enum class InlineF64Status : uint8_t { Ok, Missing, Error };

inline InlineF64Status eval_inline_f64(CompiledInlineF64Expr const& expr,
                                       Fact const& cur_fact,
                                       FactSlot const* cur_slots,
                                       Token const* token,
                                       FactSlotStore const* slot_store,
                                       double& out_val) noexcept {
    double stack[64];
    std::size_t sp = 0;
    for (auto const& insn : expr.insns) {
        switch (insn.op) {
            case InlineF64Op::PushLit:
                stack[sp++] = insn.imm;
                break;
            case InlineF64Op::PushVar: {
                Fact const* target = &cur_fact;
                FactSlot const* slots = cur_slots;
                if (insn.token_depth >= 0) {
                    target = rete_detail::resolve_lhs_fact(token, insn.token_depth);
                    if (!target) return InlineF64Status::Missing;
                    slots = slot_store ? slot_store->find(target) : nullptr;
                }
                FactSlot s{};
                if (insn.native_field != nullptr && target->is_native_backed() &&
                    target->fields.empty()) {
                    std::optional<ConstraintValue> unused_scratch;
                    if (!read_native_into_slot(*insn.native_field, *target,
                                               unused_scratch, s)) {
                        return InlineF64Status::Missing;
                    }
                } else if (slots != nullptr) {
                    s = slots[insn.slot_id];
                } else if (insn.native_field != nullptr && target->is_native_backed()) {
                    std::optional<ConstraintValue> unused_scratch;
                    if (!read_native_into_slot(*insn.native_field, *target,
                                               unused_scratch, s)) {
                        return InlineF64Status::Missing;
                    }
                } else {
                    return InlineF64Status::Missing;
                }
                switch (static_cast<ReteSlotKind>(s.kind)) {
                    case ReteSlotKind::Double:
                        stack[sp++] = std::bit_cast<double>(s.payload);
                        break;
                    case ReteSlotKind::Int64:
                        stack[sp++] = static_cast<double>(s.payload);
                        break;
                    case ReteSlotKind::UInt64:
                        stack[sp++] = static_cast<double>(static_cast<uint64_t>(s.payload));
                        break;
                    case ReteSlotKind::Missing:
                        return InlineF64Status::Missing;
                    default:
                        return InlineF64Status::Error;
                }
                break;
            }
            case InlineF64Op::Neg:
                stack[sp - 1] = -stack[sp - 1];
                break;
            case InlineF64Op::Add:
                stack[sp - 2] = stack[sp - 2] + stack[sp - 1];
                --sp;
                break;
            case InlineF64Op::Sub:
                stack[sp - 2] = stack[sp - 2] - stack[sp - 1];
                --sp;
                break;
            case InlineF64Op::Mul:
                stack[sp - 2] = stack[sp - 2] * stack[sp - 1];
                --sp;
                break;
            case InlineF64Op::Div:
                if (stack[sp - 1] == 0.0) return InlineF64Status::Error;
                stack[sp - 2] = stack[sp - 2] / stack[sp - 1];
                --sp;
                break;
        }
    }
    double const res = stack[0];
    if (!std::isfinite(res)) return InlineF64Status::Error;
    out_val = res;
    return InlineF64Status::Ok;
}

template <class Tables>
inline bool eval_typed_predicate(TypedPredicate const& pred,
                                 Tables const& tables,
                                 Fact const& fact,
                                 FactSlot const* fact_slots,
                                 Token const* token,
                                 FactSlotStore const* slot_store,
                                 ReteScratch& scratch) {
    if (pred.kind == TypedPredKind::AlwaysTrue) {
        return !pred.negated;
    }
    if (pred.kind == TypedPredKind::AlwaysFalse) {
        return pred.negated;
    }

    if (pred.kind == TypedPredKind::Temporal) {
        if (pred.temporal_op == TemporalOp::None
            || (pred.temporal_op == TemporalOp::Within && pred.imm.i64 < 0)) {
            return false;
        }
        FactSlot lhs{}, rhs{};
        if (!load_field(pred.lhs, &fact, fact_slots, token, slot_store, scratch.slots[0], lhs)) return false;
        if (!load_field(pred.rhs, &fact, fact_slots, token, slot_store, scratch.slots[1], rhs)) return false;
        if (lhs.kind != static_cast<int64_t>(ReteSlotKind::Int64)
            || rhs.kind != static_cast<int64_t>(ReteSlotKind::Int64)) {
            return false;
        }
        bool matched = false;
        switch (pred.temporal_op) {
            case TemporalOp::After:
                matched = lhs.payload > rhs.payload;
                break;
            case TemporalOp::Before:
                matched = lhs.payload < rhs.payload;
                break;
            case TemporalOp::Coincides:
                matched = lhs.payload == rhs.payload;
                break;
            case TemporalOp::Within: {
                uint64_t const diff = lhs.payload >= rhs.payload
                    ? static_cast<uint64_t>(lhs.payload) - static_cast<uint64_t>(rhs.payload)
                    : static_cast<uint64_t>(rhs.payload) - static_cast<uint64_t>(lhs.payload);
                matched = diff <= static_cast<uint64_t>(pred.imm.i64);
                break;
            }
            case TemporalOp::None:
                return false;
        }
        return pred.negated ? !matched : matched;
    }

    // Load LHS. Missing field always fails regardless of pred.negated.
    FactSlot lhs{};
    if (!load_field(pred.lhs, &fact, fact_slots, token, slot_store, scratch.slots[0], lhs)) {
        return false;
    }

    bool matched = false;
    switch (pred.kind) {
        case TypedPredKind::CmpInt64Lit:
            if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
                matched = eval_ordered(pred.op, lhs.payload, pred.imm.i64);
            } else {
                ConstraintValue tmp;
                matched = rete_detail::evaluate_compare(pred.op, slot_to_value(lhs, tmp), *pred.literal);
            }
            break;

        case TypedPredKind::CmpUInt64Lit:
            if (lhs.kind == static_cast<int64_t>(ReteSlotKind::UInt64)) {
                matched = eval_ordered(pred.op, static_cast<uint64_t>(lhs.payload), pred.imm.u64);
            } else {
                ConstraintValue tmp;
                matched = rete_detail::evaluate_compare(pred.op, slot_to_value(lhs, tmp), *pred.literal);
            }
            break;

        case TypedPredKind::CmpDoubleLit:
            if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Double)) {
                matched = eval_ordered(pred.op, std::bit_cast<double>(lhs.payload), pred.imm.f64);
            } else {
                ConstraintValue tmp;
                matched = rete_detail::evaluate_compare(pred.op, slot_to_value(lhs, tmp), *pred.literal);
            }
            break;

        case TypedPredKind::CmpBoolLit:
            if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Bool)) {
                bool const eq = (lhs.payload != 0) == (pred.imm.i64 != 0);
                matched = (pred.op == CompareOp::EQ) ? eq : !eq;
            } else {
                ConstraintValue tmp;
                matched = rete_detail::evaluate_compare(pred.op, slot_to_value(lhs, tmp), *pred.literal);
            }
            break;

        case TypedPredKind::CmpStringEqNeLit:
            if (lhs.kind == static_cast<int64_t>(ReteSlotKind::String)) {
                auto const& rhs_s = std::get<std::string>(*pred.literal);
                bool eq = (static_cast<std::size_t>(lhs.payload) == rhs_s.size());
                if (eq && !rhs_s.empty()) {
                    auto const& lhs_s = std::get<std::string>(*static_cast<ConstraintValue const*>(lhs.raw));
                    eq = (std::memcmp(lhs_s.data(), rhs_s.data(), rhs_s.size()) == 0);
                }
                matched = (pred.op == CompareOp::EQ) ? eq : !eq;
            } else {
                ConstraintValue tmp;
                matched = rete_detail::evaluate_compare(pred.op, slot_to_value(lhs, tmp), *pred.literal);
            }
            break;

        case TypedPredKind::CmpGeneralLit: {
            ConstraintValue tmp;
            matched = rete_detail::evaluate_compare(pred.op, slot_to_value(lhs, tmp), *pred.literal);
            break;
        }

        case TypedPredKind::HasFlagLit:
            if (pred.imm.u64 == 0) {
                matched = false;
            } else if (lhs.kind == static_cast<int64_t>(ReteSlotKind::UInt64)) {
                uint64_t const bits = static_cast<uint64_t>(lhs.payload);
                matched = (bits & pred.imm.u64) == pred.imm.u64;
            } else if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Int64) && lhs.payload >= 0) {
                uint64_t const bits = static_cast<uint64_t>(lhs.payload);
                matched = (bits & pred.imm.u64) == pred.imm.u64;
            } else {
                matched = false;
            }
            break;

        case TypedPredKind::InInt64List:
            if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
                int64_t const* ptr = tables.inline_i64_lists.data() + pred.inline_i64_offset;
                bool found = false;
                for (uint32_t i = 0; i < pred.inline_i64_count; ++i) {
                    if (ptr[i] == lhs.payload) {
                        found = true;
                        break;
                    }
                }
                matched = pred.negate_list ? !found : found;
                break;
            }
            [[fallthrough]];
        case TypedPredKind::InGeneralList: {
            ConstraintValue tmp;
            auto const& lv = slot_to_value(lhs, tmp);
            bool found = false;
            for (auto const& candidate : *pred.value_list) {
                if (rete_detail::evaluate_compare(CompareOp::EQ, lv, candidate)) {
                    found = true;
                    break;
                }
            }
            matched = pred.negate_list ? !found : found;
            break;
        }

        case TypedPredKind::RegexLit: {
            ConstraintValue tmp;
            auto const& lv = slot_to_value(lhs, tmp);
            ScalarTextView const ls(lv);
            if (!ls) {
                matched = false;
            } else {
                auto const& compiled = tables.compiled_regexes[pred.imm.idx];
                bool const m = std::regex_match(ls->begin(), ls->end(), compiled.pattern);
                matched = compiled.negate ? !m : m;
            }
            break;
        }

        case TypedPredKind::CmpBoundField: {
            FactSlot rhs{};
            if (!load_field(pred.rhs, &fact, fact_slots, token, slot_store, scratch.slots[1], rhs)) {
                return false;
            }
            matched = eval_compare_slots(pred.op, lhs, rhs);
            break;
        }

        case TypedPredKind::CmpInlineF64Expr: {
            auto const& expr = tables.inline_f64_exprs[pred.imm.idx];
            double rhs_val = 0.0;
            auto const status = eval_inline_f64(expr, fact, fact_slots, token, slot_store, rhs_val);
            if (status == InlineF64Status::Missing) return false;
            if (status == InlineF64Status::Error) {
                // Re-run canonical evaluator to throw exact C++ exception.
                (void)rete_detail::evaluate_lhs_expression(
                    tables.arith_exprs[expr.fallback_expr_idx], &fact, token);
                return false;
            }
            double lhs_val = 0.0;
            if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Double)) {
                lhs_val = std::bit_cast<double>(lhs.payload);
            } else if (lhs.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
                lhs_val = static_cast<double>(lhs.payload);
            } else if (lhs.kind == static_cast<int64_t>(ReteSlotKind::UInt64)) {
                lhs_val = static_cast<double>(static_cast<uint64_t>(lhs.payload));
            } else {
                matched = (pred.op == CompareOp::NE);
                break;
            }
            matched = eval_ordered(pred.op, lhs_val, rhs_val);
            break;
        }

        case TypedPredKind::CmpArithExpr: {
            scratch.slots[1] = rete_detail::evaluate_lhs_expression(
                tables.arith_exprs[pred.imm.idx], &fact, token);
            if (!scratch.slots[1].has_value()) return false;
            FactSlot rhs{};
            pack_fact_slot(&*scratch.slots[1], rhs);
            matched = eval_compare_slots(pred.op, lhs, rhs);
            break;
        }

        default:
            return false;
    }

    return pred.negated ? !matched : matched;
}

// =========================================================================
// === PREDICATE COMPILER HELPER ===========================================
// =========================================================================

template <class Tables>
class PredicateBuilder {
public:
    PredicateBuilder(Tables& tables,
                     CompiledNetwork const& network,
                     FactTypeLayout const* right_layout,
                     LhsBindingLayout const& bindings,
                     bool allow_default_nil_rhs)
        : tables_(tables),
          network_(network),
          right_layout_(right_layout),
          bindings_(bindings),
          allow_default_nil_rhs_(allow_default_nil_rhs) {}

    TypedPredicate compile(ParsedConstraint const& c) {
        TypedPredicate pred{};
        pred.negated = c.negated;
        pred.op = c.op;

        if (c.temporal_constraint) {
            auto const& tc = *c.temporal_constraint;
            pred.kind = TypedPredKind::Temporal;
            pred.temporal_op = tc.op;
            pred.imm.i64 = tc.window_ms;
            pred.lhs = make_direct_field(rete_detail::make_lhs_field_access(std::nullopt, tc.lhs_field));
            pred.rhs = make_direct_field(rete_detail::lower_lhs_field(tc.rhs, bindings_));
            return pred;
        }

        if (c.op == CompareOp::None) {
            pred.kind = !c.right_literal.has_value()
                ? TypedPredKind::AlwaysTrue
                : TypedPredKind::AlwaysFalse;
            return pred;
        }

        pred.lhs = make_field_ref(-1, right_layout_, c.left_field, c.cached_left_field_path);

        if (c.op == CompareOp::In || c.op == CompareOp::NotIn) {
            if (!c.right_value_list) {
                throw std::logic_error("IN predicate is missing its literal list");
            }
            pred.negate_list = (c.op == CompareOp::NotIn);
            tables_.owned_value_lists.push_back(*c.right_value_list);
            auto const& list = tables_.owned_value_lists.back();
            pred.value_list = &list;

            bool const all_i64 = !list.empty() && list.size() <= kMaxInlineInListSize
                && std::all_of(list.begin(), list.end(), [](ConstraintValue const& v) {
                       return std::holds_alternative<int64_t>(v);
                   });
            if (all_i64) {
                pred.kind = TypedPredKind::InInt64List;
                pred.inline_i64_offset = static_cast<uint32_t>(tables_.inline_i64_lists.size());
                pred.inline_i64_count = static_cast<uint32_t>(list.size());
                for (auto const& v : list) {
                    tables_.inline_i64_lists.push_back(std::get<int64_t>(v));
                }
            } else {
                pred.kind = TypedPredKind::InGeneralList;
            }
            return pred;
        }

        if (c.right_bound_field) {
            pred.kind = TypedPredKind::CmpBoundField;
            pred.rhs = make_direct_field(rete_detail::lower_lhs_field(*c.right_bound_field, bindings_));
            return pred;
        }

        if (c.right_arith_program) {
            uint32_t const expr_idx = static_cast<uint32_t>(tables_.arith_exprs.size());
            tables_.arith_exprs.push_back(rete_detail::lower_lhs_expression(c.right_arith_program, bindings_));

            if (is_ordered_compare(c.op)) {
                auto ast = c.right_arith_program->inspect_ast();
                bool root_double = false;
                if (can_inline_f64_expr(ast, ast.root, root_double) && root_double) {
                    CompiledInlineF64Expr inline_expr;
                    inline_expr.fallback_expr_idx = expr_idx;
                    emit_inline_f64_insns(ast, ast.root, inline_expr.insns);
                    pred.kind = TypedPredKind::CmpInlineF64Expr;
                    pred.imm.idx = static_cast<uint32_t>(tables_.inline_f64_exprs.size());
                    tables_.inline_f64_exprs.push_back(std::move(inline_expr));
                    return pred;
                }
            }

            pred.kind = TypedPredKind::CmpArithExpr;
            pred.imm.idx = expr_idx;
            return pred;
        }

        if (!c.right_literal && !allow_default_nil_rhs_) {
            throw std::logic_error("Join constraint has neither right field, expression, nor literal");
        }
        ConstraintValue const lit = c.right_literal.value_or(ConstraintValue{NilValue{}});

        if (c.op == CompareOp::Matches || c.op == CompareOp::NotMatches) {
            if (auto const* pattern_str = std::get_if<std::string>(&lit)) {
                pred.kind = TypedPredKind::RegexLit;
                pred.imm.idx = static_cast<uint32_t>(tables_.compiled_regexes.size());
                tables_.compiled_regexes.push_back(
                    ReteCompiledRegex{std::regex(*pattern_str), c.op == CompareOp::NotMatches});
            } else {
                pred.kind = TypedPredKind::AlwaysFalse;
            }
            return pred;
        }

        if (c.op == CompareOp::HasFlag) {
            auto mask = rete_detail::bit_mask_value(lit);
            pred.kind = TypedPredKind::HasFlagLit;
            pred.imm.u64 = (mask && *mask != 0) ? *mask : 0ULL;
            return pred;
        }

        tables_.owned_literals.push_back(lit);
        ConstraintValue const& stored = tables_.owned_literals.back();
        pred.literal = &stored;

        if (is_ordered_compare(c.op)) {
            if (auto const* v = std::get_if<int64_t>(&stored)) {
                pred.kind = TypedPredKind::CmpInt64Lit;
                pred.imm.i64 = *v;
                return pred;
            }
            if (auto const* v = std::get_if<uint64_t>(&stored)) {
                pred.kind = TypedPredKind::CmpUInt64Lit;
                pred.imm.u64 = *v;
                return pred;
            }
            if (auto const* v = std::get_if<double>(&stored)) {
                pred.kind = TypedPredKind::CmpDoubleLit;
                pred.imm.f64 = *v;
                return pred;
            }
            if (auto const* v = std::get_if<bool>(&stored);
                v && (c.op == CompareOp::EQ || c.op == CompareOp::NE)) {
                pred.kind = TypedPredKind::CmpBoolLit;
                pred.imm.i64 = *v ? 1 : 0;
                return pred;
            }
            if (auto const* s = std::get_if<std::string>(&stored);
                s && (c.op == CompareOp::EQ || c.op == CompareOp::NE)) {
                pred.kind = TypedPredKind::CmpStringEqNeLit;
                return pred;
            }
        }

        pred.kind = TypedPredKind::CmpGeneralLit;
        return pred;
    }

private:
    FactTypeLayout const* layout_for_access(LhsFieldAccess const& access) const noexcept {
        if (!access.token_depth) return right_layout_;
        return access.owner_type.empty() ? nullptr : network_.layout_for_type(access.owner_type);
    }

    CompiledFieldRef make_field_ref(int16_t token_depth,
                                    FactTypeLayout const* layout,
                                    std::string const& field_name,
                                    std::vector<PathSegment> const& cached_path) {
        CompiledFieldRef ref{};
        ref.token_depth = token_depth;
        if (field_name == "this") {
            ref.source = FieldSource::FactId;
            return ref;
        }
        if (layout != nullptr && cached_path.empty() && is_simple_layout_field(field_name)) {
            int32_t const slot_id = layout->find_slot(field_name);
            if (slot_id >= 0) {
                ref.source = FieldSource::DirectSlot;
                ref.slot_id = slot_id;
                ref.native_field = layout->native_field_at(slot_id);
                ref.key = StringInterner::instance().intern(field_name);
                return ref;
            }
        }
        if (!cached_path.empty() || is_complex_field_path(field_name)) {
            tables_.owned_paths.push_back(
                !cached_path.empty() ? cached_path : parse_field_path(field_name));
            ref.source = FieldSource::ComplexPath;
            ref.path = &tables_.owned_paths.back();
            return ref;
        }
        ref.source = FieldSource::SimpleKey;
        ref.key = StringInterner::instance().intern(field_name);
        return ref;
    }

    CompiledFieldRef make_direct_field(LhsFieldAccess access) {
        if (!is_complex_field_path(access.field)) access.path.clear();
        if (access.token_depth) {
            auto const* layout = layout_for_access(access);
            return make_field_ref(static_cast<int16_t>(*access.token_depth), layout, access.field, access.path);
        }
        return make_field_ref(-1, right_layout_, access.field, access.path);
    }

    bool resolve_inline_var(ExpressionDescriptor::Variable const& var,
                            int16_t& out_depth,
                            int32_t& out_slot,
                            FieldDescriptor const*& out_native_field) const {
        auto access = rete_detail::lower_lhs_variable(var, bindings_);
        auto const* layout = layout_for_access(access);
        if (!layout || !is_simple_layout_field(access.field)) return false;
        int32_t const slot = layout->find_slot(access.field);
        if (slot < 0) return false;
        out_depth = access.token_depth ? static_cast<int16_t>(*access.token_depth) : int16_t{-1};
        out_slot = slot;
        out_native_field = layout->native_field_at(slot);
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
                int16_t depth = -1;
                int32_t slot = -1;
                FieldDescriptor const* nf = nullptr;
                if (!resolve_inline_var((*ast.variables)[node.argument], depth, slot, nf)) return false;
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
                bool ld = false, rd = false;
                if (!can_inline_f64_expr(ast, node.left, ld)
                    || !can_inline_f64_expr(ast, node.right, rd)) return false;
                guaranteed_double = true;
                return true;
            }
            case ExpressionDescriptor::ScalarOp::Add:
            case ExpressionDescriptor::ScalarOp::Sub:
            case ExpressionDescriptor::ScalarOp::Mul: {
                bool ld = false, rd = false;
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

    void emit_inline_f64_insns(ExpressionDescriptor::ScalarAstView const& ast,
                               std::size_t idx,
                               std::vector<InlineF64Insn>& out) const {
        auto const& node = ast.nodes[idx];
        switch (node.op) {
            case ExpressionDescriptor::ScalarOp::Literal: {
                double val = 0.0;
                if (auto const* d = std::get_if<double>(node.literal)) val = *d;
                else if (auto const* i = std::get_if<int64_t>(node.literal)) val = static_cast<double>(*i);
                else val = static_cast<double>(std::get<uint64_t>(*node.literal));
                out.push_back({InlineF64Op::PushLit, -1, -1, nullptr, val});
                return;
            }
            case ExpressionDescriptor::ScalarOp::Variable: {
                int16_t depth = -1;
                int32_t slot = -1;
                FieldDescriptor const* nf = nullptr;
                if (!resolve_inline_var((*ast.variables)[node.argument], depth, slot, nf)) {
                    throw std::logic_error("Resolved inline var disappeared during compilation");
                }
                out.push_back({InlineF64Op::PushVar, depth, slot, nf, 0.0});
                return;
            }
            case ExpressionDescriptor::ScalarOp::Plus:
                emit_inline_f64_insns(ast, node.left, out);
                return;
            case ExpressionDescriptor::ScalarOp::Neg:
                emit_inline_f64_insns(ast, node.left, out);
                out.push_back({InlineF64Op::Neg, -1, -1, nullptr, 0.0});
                return;
            case ExpressionDescriptor::ScalarOp::Add:
            case ExpressionDescriptor::ScalarOp::Sub:
            case ExpressionDescriptor::ScalarOp::Mul:
            case ExpressionDescriptor::ScalarOp::Div:
                emit_inline_f64_insns(ast, node.left, out);
                emit_inline_f64_insns(ast, node.right, out);
                out.push_back({
                    node.op == ExpressionDescriptor::ScalarOp::Add ? InlineF64Op::Add :
                    node.op == ExpressionDescriptor::ScalarOp::Sub ? InlineF64Op::Sub :
                    node.op == ExpressionDescriptor::ScalarOp::Mul ? InlineF64Op::Mul : InlineF64Op::Div,
                    -1, -1, nullptr, 0.0});
                return;
            default:
                throw std::logic_error("Unexpected node in emit_inline_f64_insns");
        }
    }

    Tables& tables_;
    CompiledNetwork const& network_;
    FactTypeLayout const* right_layout_;
    LhsBindingLayout const& bindings_;
    bool allow_default_nil_rhs_;
};

// =========================================================================
// === ALPHA ROUTER COMPILER (NO-JIT INDEXED TREE) =========================
// =========================================================================

class AlphaRouterCompiler {
public:
    AlphaRouterCompiler(CompiledAlphaRouter& router, CompiledNetwork& network)
        : router_(router), network_(network) {}

    void compile(EntryPointNode& entry_node,
                 std::unordered_set<ReteNode const*> const& beta_root_set,
                 std::unordered_set<ReteNode const*>& bypassed_roots) {
        std::unordered_map<ReteNode const*, int32_t> node_to_exit;
        discover_exits(&entry_node, node_to_exit, beta_root_set, bypassed_roots);
        if (!router_.exits.empty()) {
            build_group(&entry_node, node_to_exit);
        }
        router_.compiled = true;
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
                        std::unordered_map<ReteNode const*, int32_t>& node_to_exit,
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
            int32_t const exit_idx = static_cast<int32_t>(router_.exits.size());
            AlphaExit exit;
            exit.exit_slot = network_.mem_slot_counts.alpha++;
            exit.direct_terminals = std::move(direct_terminals);
            exit.beta_children = std::move(non_alpha_children);
            router_.exits.push_back(std::move(exit));
            node_to_exit[node] = exit_idx;
        }
    }

    static int32_t build_interval_node(AlphaIntervalTable& table,
                                       std::vector<AlphaIntervalItem> const& items) {
        if (items.empty()) return -1;
        int32_t const node_idx = static_cast<int32_t>(table.nodes.size());
        table.nodes.emplace_back();

        if (items.size() <= 4) {
            uint32_t const begin = static_cast<uint32_t>(table.items.size());
            table.items.insert(table.items.end(), items.begin(), items.end());
            table.nodes[node_idx] = AlphaIntervalTreeNode{
                0, begin, static_cast<uint32_t>(table.items.size()), -1, -1};
            return node_idx;
        }

        std::vector<int64_t> mids;
        mids.reserve(items.size());
        for (auto const& it : items) {
            mids.push_back(it.lo + (it.hi - it.lo) / 2);
        }
        std::nth_element(mids.begin(), mids.begin() + mids.size() / 2, mids.end());
        int64_t const pivot = mids[mids.size() / 2];

        std::vector<AlphaIntervalItem> left, cross, right;
        for (auto const& it : items) {
            if (it.hi <= pivot) left.push_back(it);
            else if (it.lo >= pivot) right.push_back(it);
            else cross.push_back(it);
        }

        if (left.empty() && right.empty()) {
            uint32_t const begin = static_cast<uint32_t>(table.items.size());
            table.items.insert(table.items.end(), items.begin(), items.end());
            table.nodes[node_idx] = AlphaIntervalTreeNode{
                pivot, begin, static_cast<uint32_t>(table.items.size()), -1, -1};
            return node_idx;
        }

        uint32_t const begin = static_cast<uint32_t>(table.items.size());
        table.items.insert(table.items.end(), cross.begin(), cross.end());
        uint32_t const end = static_cast<uint32_t>(table.items.size());

        int32_t const lc = build_interval_node(table, left);
        int32_t const rc = build_interval_node(table, right);
        table.nodes[node_idx] = AlphaIntervalTreeNode{pivot, begin, end, lc, rc};
        return node_idx;
    }

    uint32_t build_group(ReteNode const* parent,
                         std::unordered_map<ReteNode const*, int32_t> const& node_to_exit) {
        uint32_t const group_idx = static_cast<uint32_t>(router_.groups.size());
        router_.groups.emplace_back();

        if (auto it = node_to_exit.find(parent); it != node_to_exit.end()) {
            router_.groups[group_idx].direct_exit = it->second;
        }

        std::vector<AlphaNode const*> alpha_children;
        for (auto const& child_weak : parent->get_children()) {
            auto child = child_weak.lock();
            if (child && child->kind == NodeKind::Alpha) {
                alpha_children.push_back(static_cast<AlphaNode const*>(child.get()));
            }
        }
        if (alpha_children.empty()) return group_idx;

        struct RawEq { int64_t key; AlphaNode const* node; };
        struct RawInterval { int64_t lo; int64_t hi; AlphaNode const* parent; AlphaNode const* leaf; };

        std::map<int32_t, std::vector<RawEq>> eq_groups;
        std::map<int32_t, std::vector<RawInterval>> interval_groups;
        std::unordered_set<AlphaNode const*> classified;

        if (alpha_children.size() >= 4 && router_.layout != nullptr) {
            for (AlphaNode const* child : alpha_children) {
                auto const& c1 = child->get_constraint();
                if (c1.negated || c1.right_arith_program || !c1.cached_left_field_path.empty()
                    || !is_simple_layout_field(c1.left_field) || !c1.right_literal
                    || !std::holds_alternative<int64_t>(*c1.right_literal)) {
                    continue;
                }
                int32_t const slot_id = router_.layout->find_slot(c1.left_field);
                if (slot_id < 0) continue;
                int64_t const k1 = std::get<int64_t>(*c1.right_literal);
                if (!is_safe_int_bound(k1)) continue;

                if (c1.op == CompareOp::EQ) {
                    eq_groups[slot_id].push_back({k1, child});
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
                        if (!c2.negated && c2.op == CompareOp::LT && !c2.right_arith_program
                            && c2.cached_left_field_path.empty()
                            && c2.left_field == c1.left_field
                            && c2.right_literal && std::holds_alternative<int64_t>(*c2.right_literal)) {
                            int64_t const k2 = std::get<int64_t>(*c2.right_literal);
                            if (is_safe_int_bound(k2) && k1 < k2) {
                                interval_groups[slot_id].push_back({k1, k2, child, only_alpha});
                                classified.insert(child);
                            }
                        }
                    }
                }
            }

            for (auto it = eq_groups.begin(); it != eq_groups.end(); ) {
                auto& vec = it->second;
                std::sort(vec.begin(), vec.end(),
                          [](RawEq const& a, RawEq const& b) { return a.key < b.key; });
                bool distinct = true;
                for (std::size_t i = 1; i < vec.size(); ++i) {
                    if (vec[i].key == vec[i - 1].key) { distinct = false; break; }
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
                    for (auto const& item : it->second) classified.erase(item.parent);
                    it = interval_groups.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // Build child groups first (router_.groups may reallocate during recursion).
        std::vector<AlphaEqTable> built_eq;
        for (auto const& [slot_id, vec] : eq_groups) {
            std::vector<std::pair<int64_t, uint32_t>> entries;
            entries.reserve(vec.size());
            for (auto const& item : vec) {
                entries.emplace_back(item.key, build_group(item.node, node_to_exit));
            }
            AlphaEqTable table;
            table.build(slot_id, entries);
            table.native_field = router_.layout ? router_.layout->native_field_at(slot_id) : nullptr;
            built_eq.push_back(std::move(table));
        }

        std::vector<AlphaIntervalTable> built_intervals;
        for (auto const& [slot_id, vec] : interval_groups) {
            std::vector<AlphaIntervalItem> items;
            items.reserve(vec.size());
            for (auto const& item : vec) {
                items.push_back({item.lo, item.hi, build_group(item.leaf, node_to_exit)});
            }
            AlphaIntervalTable table;
            table.slot_id = slot_id;
            table.native_field = router_.layout ? router_.layout->native_field_at(slot_id) : nullptr;
            table.items.reserve(items.size());
            build_interval_node(table, items);
            built_intervals.push_back(std::move(table));
        }

        LhsBindingLayout empty_bindings;
        PredicateBuilder<CompiledAlphaRouter> builder(
            router_, network_, router_.layout, empty_bindings, true);
        std::vector<AlphaGeneralBranch> built_general;
        for (AlphaNode const* child : alpha_children) {
            if (classified.count(child) != 0) continue;
            TypedPredicate pred = builder.compile(child->get_constraint());
            uint32_t const child_grp = build_group(child, node_to_exit);
            built_general.push_back({std::move(pred), child_grp});
        }

        auto& grp = router_.groups[group_idx];
        grp.eq_tables = std::move(built_eq);
        grp.interval_tables = std::move(built_intervals);
        grp.general_branches = std::move(built_general);
        return group_idx;
    }

    CompiledAlphaRouter& router_;
    CompiledNetwork& network_;
};

// =========================================================================
// === BETA / ACCUMULATE / UNNEST PREDICATE COMPILER =======================
// =========================================================================

void compile_predicate_tree_node(ConstraintNode const* node,
                                 std::span<ParsedConstraint const> constraints,
                                 PredicateBuilder<RetePredicateProgram>& builder,
                                 RetePredicateProgram& program,
                                 std::size_t& leaf,
                                 std::size_t depth) {
    if (depth > kMaxConstraintTreeDepth) {
        throw std::length_error("RETE constraint tree nesting limit exceeded");
    }
    if (!node) {
        uint32_t const p_idx = static_cast<uint32_t>(program.predicates.size());
        TypedPredicate t{};
        t.kind = TypedPredKind::AlwaysTrue;
        program.predicates.push_back(t);
        program.tree_ops.push_back({PredicateTreeOp::Kind::Leaf, p_idx, 0});
        return;
    }
    if (node->type == NodeType::LEAF) {
        if (leaf >= constraints.size()) {
            throw std::logic_error("RETE constraint tree leaf index out of range");
        }
        uint32_t const p_idx = static_cast<uint32_t>(program.predicates.size());
        program.predicates.push_back(builder.compile(constraints[leaf++]));
        program.tree_ops.push_back({PredicateTreeOp::Kind::Leaf, p_idx, 0});
        return;
    }
    if (node->type == NodeType::AND || node->type == NodeType::OR) {
        std::size_t const op_idx = program.tree_ops.size();
        auto const kind = node->type == NodeType::AND
            ? PredicateTreeOp::Kind::And
            : PredicateTreeOp::Kind::Or;
        program.tree_ops.push_back({kind, 0, static_cast<uint32_t>(node->children.size())});
        // Reserve contiguous child slots right after? No, children may have subtrees!
        // Use a child_indices layout? Actually, pre-order traversal with next_sibling or child offsets:
        // Simpler: store children sequentially in a separate flat vector or reserve child range before recursing!
        // Let's reserve `children.size()` slots right now, then recurse into each slot!
        uint32_t const first_child = static_cast<uint32_t>(program.tree_ops.size());
        program.tree_ops[op_idx].index = first_child;
        program.tree_ops.resize(first_child + node->children.size());
        for (std::size_t i = 0; i < node->children.size(); ++i) {
            std::size_t const slot = first_child + i;
            auto const* child = node->children[i].get();
            if (!child) {
                uint32_t const p_idx = static_cast<uint32_t>(program.predicates.size());
                TypedPredicate t{};
                t.kind = TypedPredKind::AlwaysTrue;
                program.predicates.push_back(t);
                program.tree_ops[slot] = {PredicateTreeOp::Kind::Leaf, p_idx, 0};
            } else if (child->type == NodeType::LEAF) {
                if (leaf >= constraints.size()) {
                    throw std::logic_error("RETE constraint tree leaf index out of range");
                }
                uint32_t const p_idx = static_cast<uint32_t>(program.predicates.size());
                program.predicates.push_back(builder.compile(constraints[leaf++]));
                program.tree_ops[slot] = {PredicateTreeOp::Kind::Leaf, p_idx, 0};
            } else {
                // Compound child: place a placeholder at `slot`, then populate its children at the end.
                if (depth + 1 > kMaxConstraintTreeDepth) {
                    throw std::length_error("RETE constraint tree nesting limit exceeded");
                }
                if (child->type != NodeType::AND && child->type != NodeType::OR) {
                    throw std::logic_error("Unsupported RETE constraint tree node type");
                }
                auto const ckind = child->type == NodeType::AND
                    ? PredicateTreeOp::Kind::And
                    : PredicateTreeOp::Kind::Or;
                // Recursively fill a helper lambda to populate `slot` in place.
                auto fill_compound = [&](auto& self, std::size_t target_slot,
                                         ConstraintNode const* cn, std::size_t d) -> void {
                    if (d > kMaxConstraintTreeDepth) {
                        throw std::length_error("RETE constraint tree nesting limit exceeded");
                    }
                    uint32_t const fc = static_cast<uint32_t>(program.tree_ops.size());
                    program.tree_ops[target_slot] = {
                        cn->type == NodeType::AND ? PredicateTreeOp::Kind::And : PredicateTreeOp::Kind::Or,
                        fc,
                        static_cast<uint32_t>(cn->children.size())
                    };
                    program.tree_ops.resize(fc + cn->children.size());
                    for (std::size_t j = 0; j < cn->children.size(); ++j) {
                        auto const* sub = cn->children[j].get();
                        if (!sub) {
                            uint32_t const pi = static_cast<uint32_t>(program.predicates.size());
                            TypedPredicate t{};
                            t.kind = TypedPredKind::AlwaysTrue;
                            program.predicates.push_back(t);
                            program.tree_ops[fc + j] = {PredicateTreeOp::Kind::Leaf, pi, 0};
                        } else if (sub->type == NodeType::LEAF) {
                            if (leaf >= constraints.size()) {
                                throw std::logic_error("RETE constraint tree leaf index out of range");
                            }
                            uint32_t const pi = static_cast<uint32_t>(program.predicates.size());
                            program.predicates.push_back(builder.compile(constraints[leaf++]));
                            program.tree_ops[fc + j] = {PredicateTreeOp::Kind::Leaf, pi, 0};
                        } else if (sub->type == NodeType::AND || sub->type == NodeType::OR) {
                            self(self, fc + j, sub, d + 1);
                        } else {
                            throw std::logic_error("Unsupported RETE constraint tree node type");
                        }
                    }
                };
                (void)ckind;
                fill_compound(fill_compound, slot, child, depth + 1);
            }
        }
        return;
    }
    throw std::logic_error("Unsupported RETE constraint tree node type");
}

void compile_predicate_program(RetePredicateProgram& program,
                               CompiledNetwork const& network,
                               std::string const& right_fact_type,
                               LhsBindingLayout const& bindings,
                               bool allow_default_nil_rhs,
                               ConstraintNode const* root,
                               std::span<ParsedConstraint const> constraints) {
    program = RetePredicateProgram{};
    FactTypeLayout const* right_layout =
        right_fact_type.empty() ? nullptr : network.layout_for_type(right_fact_type);
    PredicateBuilder<RetePredicateProgram> builder(
        program, network, right_layout, bindings, allow_default_nil_rhs);

    if (!root) {
        program.is_flat_and = true;
        program.predicates.reserve(constraints.size());
        for (auto const& c : constraints) {
            program.predicates.push_back(builder.compile(c));
        }
    } else {
        program.is_flat_and = false;
        std::size_t leaf = 0;
        compile_predicate_tree_node(root, constraints, builder, program, leaf, 0);
    }
    program.compiled = true;
}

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
                    auto const access = rete_detail::lower_lhs_variable(var, {});
                    if (is_simple_layout_field(access.field))
                        fields.insert(access.field);
                }
            }
        }
        collect_alpha_tree_fields(alpha, fields);
    }
}

void collect_constraint_fields(
    std::span<ParsedConstraint const> constraints,
    std::string const& right_fact_type,
    LhsBindingLayout const& bindings,
    std::map<std::string, std::set<std::string>>& fields_by_type) {
    auto add = [&](std::string const& type, std::string const& field) {
        if (!type.empty() && is_simple_layout_field(field))
            fields_by_type[type].insert(field);
    };
    for (auto const& c : constraints) {
        if (c.temporal_constraint) add(right_fact_type, c.temporal_constraint->lhs_field);
        else add(right_fact_type, c.left_field);
    }
    for (auto const& access : rete_detail::predicate_accesses(constraints, bindings))
        add(access.token_depth ? access.owner_type : right_fact_type, access.field);
}

// =========================================================================
// === ALPHA ROUTER EVALUATION =============================================
// =========================================================================

template <class OnExit>
void eval_alpha_group(CompiledAlphaRouter const& router,
                      uint32_t group_idx,
                      Fact const& fact,
                      FactSlot const* slots,
                      ReteScratch& scratch,
                      OnExit&& on_exit) {
    auto const& grp = router.groups[group_idx];
    if (grp.direct_exit >= 0) {
        on_exit(static_cast<std::size_t>(grp.direct_exit));
    }

    auto read_indexed_slot = [&](int32_t slot_id, FieldDescriptor const* nf, FactSlot& out) noexcept -> bool {
        if (nf != nullptr && fact.is_native_backed() && fact.fields.empty()) {
            return read_native_into_slot(*nf, fact, scratch.slots[0], out);
        }
        if (slots != nullptr) {
            out = slots[slot_id];
            return out.kind != static_cast<int64_t>(ReteSlotKind::Missing);
        }
        if (nf != nullptr && fact.is_native_backed()) {
            return read_native_into_slot(*nf, fact, scratch.slots[0], out);
        }
        return false;
    };

    if (slots != nullptr || fact.is_native_backed()) {
        for (auto const& eq : grp.eq_tables) {
            FactSlot s{};
            int64_t q = 0;
            if (read_indexed_slot(eq.slot_id, eq.native_field, s) &&
                slot_to_floor_i64(s, q, /*require_exact=*/true)) {
                int32_t const child = eq.find(q);
                if (child >= 0) {
                    eval_alpha_group(router, static_cast<uint32_t>(child), fact, slots, scratch, on_exit);
                }
            }
        }

        for (auto const& iv : grp.interval_tables) {
            if (iv.nodes.empty()) continue;
            FactSlot s{};
            int64_t q = 0;
            if (!read_indexed_slot(iv.slot_id, iv.native_field, s) ||
                !slot_to_floor_i64(s, q, /*require_exact=*/false)) continue;
            int32_t cur = 0;
            while (cur >= 0) {
                auto const& node = iv.nodes[static_cast<std::size_t>(cur)];
                for (uint32_t i = node.item_begin; i < node.item_end; ++i) {
                    auto const& item = iv.items[i];
                    if (q >= item.lo && q < item.hi) {
                        eval_alpha_group(router, item.group_idx, fact, slots, scratch, on_exit);
                    }
                }
                cur = (q < node.pivot) ? node.left_child : node.right_child;
            }
        }
    }

    for (auto const& branch : grp.general_branches) {
        if (eval_typed_predicate(branch.predicate, router, fact, slots, nullptr, nullptr, scratch)) {
            eval_alpha_group(router, branch.child_group, fact, slots, scratch, on_exit);
        }
    }
}

bool eval_predicate_tree_node(RetePredicateProgram const& program,
                              uint32_t op_idx,
                              Fact const& fact,
                              FactSlot const* fact_slots,
                              Token const* token,
                              FactSlotStore const* slot_store,
                              ReteScratch& scratch) {
    auto const& op = program.tree_ops[op_idx];
    switch (op.kind) {
        case PredicateTreeOp::Kind::Leaf:
            return eval_typed_predicate(
                program.predicates[op.index], program, fact, fact_slots, token, slot_store, scratch);
        case PredicateTreeOp::Kind::And:
            for (uint32_t i = 0; i < op.count; ++i) {
                if (!eval_predicate_tree_node(program, op.index + i, fact, fact_slots, token, slot_store, scratch)) {
                    return false;
                }
            }
            return true;
        case PredicateTreeOp::Kind::Or:
            for (uint32_t i = 0; i < op.count; ++i) {
                if (eval_predicate_tree_node(program, op.index + i, fact, fact_slots, token, slot_store, scratch)) {
                    return true;
                }
            }
            return false;
    }
    return false;
}

} // namespace

ReteMirPlan::ReteMirPlan() = default;
ReteMirPlan::~ReteMirPlan() = default;

void ReteMirPlan::build_fact_layouts(CompiledNetwork& network, TypeCatalog const* type_catalog) {
    std::map<std::string, std::set<std::string>> fields_by_type;

    for (auto const& [type, entry] : network.alpha_entry_points) {
        if (!entry) continue;
        collect_alpha_tree_fields(entry.get(), fields_by_type[type]);
    }
    for (auto const& [stream, by_type] : network.named_entry_points) {
        (void)stream;
        for (auto const& [type, entry] : by_type) {
            if (!entry) continue;
            collect_alpha_tree_fields(entry.get(), fields_by_type[type]);
        }
    }
    for (auto const& node : network.all_nodes) {
        if (!node) continue;
        switch (node->kind) {
            case NodeKind::HashedJoin: {
                auto const& hj = static_cast<HashedJoinNode const&>(*node);
                collect_constraint_fields(
                    hj.join_constraints_, hj.right_fact_type_, hj.binding_layout_, fields_by_type);
                if (!hj.right_fact_type_.empty() && is_simple_layout_field(hj.right_hash_key_.field)) {
                    fields_by_type[hj.right_fact_type_].insert(hj.right_hash_key_.field);
                }
                std::string const left_type = hj.left_hash_key_.owner_type;
                if (!left_type.empty() && is_simple_layout_field(hj.left_hash_key_.field)) {
                    fields_by_type[left_type].insert(hj.left_hash_key_.field);
                }
                break;
            }
            case NodeKind::CrossProductJoin: {
                auto const& cpj = static_cast<CrossProductJoinNode const&>(*node);
                collect_constraint_fields(
                    cpj.join_constraints_, cpj.right_fact_type_, cpj.binding_layout_, fields_by_type);
                break;
            }
            case NodeKind::Not:
            case NodeKind::Exists: {
                auto const& bc = static_cast<BetaConditionNode const&>(*node);
                collect_constraint_fields(
                    bc.join_constraints, bc.right_fact_type_, bc.binding_layout_, fields_by_type);
                if (bc.left_hash_key_) {
                    if (!bc.right_fact_type_.empty() && is_simple_layout_field(bc.right_hash_key_.field)) {
                        fields_by_type[bc.right_fact_type_].insert(bc.right_hash_key_.field);
                    }
                    std::string const left_type = bc.left_hash_key_->owner_type;
                    if (!left_type.empty() && is_simple_layout_field(bc.left_hash_key_->field)) {
                        fields_by_type[left_type].insert(bc.left_hash_key_->field);
                    }
                }
                break;
            }
            case NodeKind::Accumulate: {
                auto const& acc = static_cast<AccumulateNode const&>(*node);
                collect_constraint_fields(
                    acc.join_constraints, acc.source_fact_type_, acc.binding_layout_, fields_by_type);
                collect_constraint_fields(
                    acc.result_constraints, acc.result_fact_type, acc.binding_layout_, fields_by_type);
                break;
            }
            case NodeKind::Unnest: {
                auto const& un = static_cast<UnnestNode const&>(*node);
                collect_constraint_fields(
                    un.constraints_, un.target_fact_type_, un.binding_layout_, fields_by_type);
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
        layout.type_desc = type_catalog ? type_catalog->find_by_name(type_name) : nullptr;
        layout.fields.reserve(field_set.size());
        for (auto const& field : field_set) {
            layout.fields.push_back(StringInterner::instance().intern(field));
        }
        std::sort(layout.fields.begin(), layout.fields.end());
        layout.native_fields.resize(layout.fields.size(), nullptr);
        bool all_native = (layout.type_desc != nullptr);
        if (layout.type_desc != nullptr) {
            for (std::size_t i = 0; i < layout.fields.size(); ++i) {
                auto const* fd = layout.type_desc->find_field(layout.fields[i]);
                if (fd && fd->is_native_inline) {
                    layout.native_fields[i] = fd;
                } else {
                    all_native = false;
                }
            }
        }
        layout.all_fields_native = all_native;
        network.fact_type_to_layout[type_name] = layout.type_id;
        network.fact_layouts.push_back(std::move(layout));
    }
}

std::unique_ptr<ReteMirPlan> ReteMirPlan::compile(CompiledNetwork& network,
                                                  TypeCatalog const* type_catalog) {
    auto plan = std::unique_ptr<ReteMirPlan>(new ReteMirPlan());

    // Step 1: Build immutable flat FactTypeLayouts for all types in this KB.
    build_fact_layouts(network, type_catalog);
    network.mem_slot_counts.alpha = 0;

    // Step 2: Compile indexed no-JIT Alpha routers per EntryPointNode.
    std::unordered_set<ReteNode const*> const beta_root_set(
        network.beta_root_nodes.begin(), network.beta_root_nodes.end());
    std::unordered_set<ReteNode const*> bypassed_roots;

    auto compile_entry = [&](std::string const& type, std::shared_ptr<ReteNode> const& entry_ptr) {
        if (!entry_ptr || entry_ptr->kind != NodeKind::EntryPoint) return;
        auto& entry = static_cast<EntryPointNode&>(*entry_ptr);
        entry.alpha_router_ = CompiledAlphaRouter{};
        entry.alpha_router_.layout = network.layout_for_type(type);
        AlphaRouterCompiler compiler(entry.alpha_router_, network);
        compiler.compile(entry, beta_root_set, bypassed_roots);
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

    // Step 3: Compile typed predicate tables for Beta / Accumulate / Unnest nodes + hash key slots.
    for (auto const& node : network.all_nodes) {
        if (!node) continue;
        switch (node->kind) {
            case NodeKind::HashedJoin: {
                auto& hj = static_cast<HashedJoinNode&>(*node);
                if (auto const* rl = hj.right_fact_type_.empty() ? nullptr : network.layout_for_type(hj.right_fact_type_)) {
                    if (is_simple_layout_field(hj.right_hash_key_.field)) {
                        hj.right_hash_slot_ = rl->find_slot(hj.right_hash_key_.field);
                        hj.right_native_field_ = rl->native_field_at(hj.right_hash_slot_);
                    }
                }
                std::string const lt = hj.left_hash_key_.owner_type;
                if (auto const* ll = lt.empty() ? nullptr : network.layout_for_type(lt)) {
                    if (is_simple_layout_field(hj.left_hash_key_.field)) {
                        hj.left_hash_slot_ = ll->find_slot(hj.left_hash_key_.field);
                        hj.left_native_field_ = ll->native_field_at(hj.left_hash_slot_);
                    }
                }
                compile_predicate_program(
                    hj.join_program_, network, hj.right_fact_type_, hj.binding_layout_,
                    false, nullptr, hj.join_constraints_);
                break;
            }
            case NodeKind::CrossProductJoin: {
                auto& cpj = static_cast<CrossProductJoinNode&>(*node);
                if (cpj.is_unconstrained()) break;
                compile_predicate_program(
                    cpj.join_program_, network, cpj.right_fact_type_, cpj.binding_layout_,
                    false, cpj.predicate_tree_.get(), cpj.join_constraints_);
                break;
            }
            case NodeKind::Not:
            case NodeKind::Exists: {
                auto& bc = static_cast<BetaConditionNode&>(*node);
                if (bc.left_hash_key_) {
                    if (auto const* rl = bc.right_fact_type_.empty() ? nullptr : network.layout_for_type(bc.right_fact_type_)) {
                        if (is_simple_layout_field(bc.right_hash_key_.field)) {
                            bc.right_hash_slot_ = rl->find_slot(bc.right_hash_key_.field);
                            bc.right_native_field_ = rl->native_field_at(bc.right_hash_slot_);
                        }
                    }
                    std::string const lt = bc.left_hash_key_->owner_type;
                    if (auto const* ll = lt.empty() ? nullptr : network.layout_for_type(lt)) {
                        if (is_simple_layout_field(bc.left_hash_key_->field)) {
                            bc.left_hash_slot_ = ll->find_slot(bc.left_hash_key_->field);
                            bc.left_native_field_ = ll->native_field_at(bc.left_hash_slot_);
                        }
                    }
                }
                compile_predicate_program(
                    bc.join_program_, network, bc.right_fact_type_, bc.binding_layout_,
                    false, bc.predicate_tree_.get(), bc.join_constraints);
                break;
            }
            case NodeKind::Accumulate: {
                auto& acc = static_cast<AccumulateNode&>(*node);
                compile_predicate_program(
                    acc.source_program_, network, acc.source_fact_type_, acc.binding_layout_,
                    acc.source_root != nullptr, acc.source_root.get(), acc.join_constraints);
                compile_predicate_program(
                    acc.result_program_, network, acc.result_fact_type, acc.binding_layout_,
                    true, acc.result_root.get(), acc.result_constraints);
                break;
            }
            case NodeKind::Unnest: {
                auto& unnest = static_cast<UnnestNode&>(*node);
                compile_predicate_program(
                    unnest.unnest_program_, network, unnest.target_fact_type_, unnest.binding_layout_,
                    true, unnest.predicate_tree_.get(), unnest.constraints_);
                break;
            }
            default:
                break;
        }
    }

    return plan;
}

// =========================================================================
// === ALPHA ROUTER RUNTIME DISPATCH =======================================
// =========================================================================

void dispatch_alpha_router_single(CompiledAlphaRouter const& router,
                                  StatefulSession& session,
                                  Fact* fact,
                                  FactSlot const* slots,
                                  PropagationType p_type) {
    if (!fact || router.exits.empty()) return;
    if (!router.compiled || router.groups.empty()) {
        throw std::runtime_error("RETE alpha router is not compiled");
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
    ReteScratch scratch;

    if (p_type == PropagationType::ASSERT) {
        eval_alpha_group(router, 0, *fact, slots, scratch, [&](std::size_t exit_idx) {
            auto const& exit = router.exits[exit_idx];
            alpha_mems[exit.exit_slot].set(fact->id);
            for (auto* term : exit.direct_terminals) {
                term->right_activate_direct(session, fact, PropagationType::ASSERT);
            }
            for (auto* child : exit.beta_children) {
                child->right_activate(session, fact, PropagationType::ASSERT);
            }
        });
        return;
    }

    // MODIFY: collect passing exits and diff against FlatFactBitset.
    std::vector<uint8_t> now_passing(router.exits.size(), 0);
    eval_alpha_group(router, 0, *fact, slots, scratch, [&](std::size_t exit_idx) {
        now_passing[exit_idx] = 1;
    });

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
                                 PropagationType p_type) {
    if (facts.empty() || router.exits.empty()) return;
    if (!router.compiled || router.groups.empty()) {
        throw std::runtime_error("RETE alpha router is not compiled");
    }
    if (p_type != PropagationType::ASSERT) {
        for (std::size_t i = 0; i < facts.size(); ++i) {
            dispatch_alpha_router_single(
                router, session, facts[i],
                i < fact_slots.size() ? fact_slots[i] : nullptr,
                p_type);
        }
        return;
    }

    rete_detail::g_alpha_checks.fetch_add(facts.size(), std::memory_order_relaxed);
    auto& alpha_mems = session.net_mem().alpha;
    ReteScratch scratch;

    // Fast path: single exit.
    if (router.exits.size() == 1) {
        auto const& exit = router.exits[0];
        auto& bits = alpha_mems[exit.exit_slot];
        std::vector<Fact*> survivors;
        survivors.reserve(facts.size());

        for (std::size_t i = 0; i < facts.size(); ++i) {
            Fact* f = facts[i];
            FactSlot const* s = i < fact_slots.size() ? fact_slots[i] : nullptr;
            bool hit = false;
            eval_alpha_group(router, 0, *f, s, scratch, [&](std::size_t) { hit = true; });
            if (hit) {
                bits.set(f->id);
                survivors.push_back(f);
            }
        }

        if (survivors.empty()) return;
        for (auto* term : exit.direct_terminals) {
            term->right_activate_direct_batch(session, survivors);
        }
        for (auto* child : exit.beta_children) {
            child->right_activate_batch(session, survivors, PropagationType::ASSERT);
        }
        return;
    }

    // Multi-exit CSR scatter path.
    std::size_t const num_exits = router.exits.size();
    std::vector<uint32_t> counts(num_exits, 0);
    std::vector<uint64_t> hits;
    hits.reserve(facts.size() * 2);

    for (std::size_t i = 0; i < facts.size(); ++i) {
        Fact* f = facts[i];
        FactSlot const* s = i < fact_slots.size() ? fact_slots[i] : nullptr;
        eval_alpha_group(router, 0, *f, s, scratch, [&](std::size_t exit_idx) {
            ++counts[exit_idx];
            hits.push_back((static_cast<uint64_t>(exit_idx) << 32) | static_cast<uint32_t>(i));
        });
    }

    if (hits.empty()) return;

    std::vector<uint32_t> offsets(num_exits + 1, 0);
    for (std::size_t i = 0; i < num_exits; ++i) {
        offsets[i + 1] = offsets[i] + counts[i];
    }
    std::vector<uint32_t> write_pos = offsets;
    std::vector<Fact*> flat_facts(hits.size());

    for (uint64_t packed : hits) {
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

// =========================================================================
// === BETA / ACCUMULATE / UNNEST PREDICATE EXECUTION ======================
// =========================================================================

bool execute_rete_predicate(RetePredicateProgram const& program,
                            Fact const& fact,
                            FactSlot const* fact_slots,
                            Token const* token,
                            FactSlotStore const* slot_store) {
    if (!program.compiled) {
        throw std::runtime_error("RETE predicate is not compiled");
    }
    ReteScratch scratch;
    if (program.is_flat_and) {
        for (auto const& pred : program.predicates) {
            if (!eval_typed_predicate(pred, program, fact, fact_slots, token, slot_store, scratch)) {
                return false;
            }
        }
        return true;
    }
    if (program.tree_ops.empty()) return true;
    return eval_predicate_tree_node(program, 0, fact, fact_slots, token, slot_store, scratch);
}

} // namespace rulesforge
