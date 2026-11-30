#include "execution/rhs_backend_plan.hpp"

#include "model/parsed_rule.hpp"
#include "model/rhs_actions.hpp"

#include <mir.h>
#include <mir-gen.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <sstream>
#include <string>
#include <vector>

namespace rulesforge {

struct RhsBackendPlan::MirState {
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

constexpr std::size_t kMaxNestingDepth = 64;
constexpr std::size_t kMaxContinuations = 65536;

bool is_linear_command_action(CompiledAction const& action) {
    switch (action.type) {
        case RhsActionType::CALL:
        case RhsActionType::UPDATE:
        case RhsActionType::INSERT:
        case RhsActionType::INSERT_LOGICAL:
        case RhsActionType::RETRACT:
        case RhsActionType::HALT:
        case RhsActionType::SET_FOCUS:
            return true;
        case RhsActionType::IF:
        case RhsActionType::SWITCH:
        case RhsActionType::FOR:
        case RhsActionType::WHILE:
        case RhsActionType::BREAK:
        case RhsActionType::CONTINUE:
            return false;
    }
    return false;
}

bool block_has_script_call(std::vector<CompiledAction> const& actions) {
    for (auto const& action : actions) {
        if (action.type == RhsActionType::CALL) {
            return true;
        }
        if (action.type == RhsActionType::IF) {
            if (block_has_script_call(action.then_actions) || block_has_script_call(action.else_actions)) {
                return true;
            }
        } else if (action.type == RhsActionType::SWITCH) {
            for (auto const& switch_case : action.switch_cases) {
                if (block_has_script_call(switch_case.actions)) {
                    return true;
                }
            }
        } else if (action.type == RhsActionType::FOR || action.type == RhsActionType::WHILE) {
            if (block_has_script_call(action.body_actions)) {
                return true;
            }
        }
    }
    return false;
}

void add_unique_reason(std::vector<std::string>& reasons, char const* reason) {
    if (std::find(reasons.begin(), reasons.end(), reason) == reasons.end()) {
        reasons.emplace_back(reason);
    }
}

struct ValidationStats {
    std::size_t command_count = 0;
    std::size_t condition_count = 0;
    std::size_t continuation_budget = 1;  // entry label
};

bool add_budget(ValidationStats& stats, std::size_t delta, std::string& reason_out) {
    if (delta > kMaxContinuations || stats.continuation_budget > kMaxContinuations - delta) {
        reason_out = "rhs_action_limit_exceeded";
        return false;
    }
    stats.continuation_budget += delta;
    return true;
}

bool validate_actions(std::vector<CompiledAction> const& actions,
                      bool in_loop,
                      std::size_t depth,
                      std::size_t loop_slots,
                      ValidationStats& stats,
                      std::string& reason_out) {
    if (depth > kMaxNestingDepth) {
        reason_out = "rhs_nesting_limit_exceeded";
        return false;
    }

    for (CompiledAction const& action : actions) {
        if (is_linear_command_action(action)) {
            ++stats.command_count;
            if (!add_budget(stats, 1, reason_out)) return false;
            continue;
        }

        if (action.type == RhsActionType::IF) {
            if (!action.condition) {
                reason_out = "condition_missing";
                return false;
            }
            ++stats.condition_count;
            if (!add_budget(stats, 5, reason_out)) return false;
            if (!validate_actions(action.then_actions, in_loop, depth + 1, loop_slots, stats, reason_out)) {
                return false;
            }
            if (!validate_actions(action.else_actions, in_loop, depth + 1, loop_slots, stats, reason_out)) {
                return false;
            }
            continue;
        }

        if (action.type == RhsActionType::SWITCH) {
            if (!action.switch_expr) {
                reason_out = "condition_missing";
                return false;
            }
            if (!add_budget(stats, 1, reason_out)) return false;

            bool has_case = false;
            SwitchCase const* default_case = nullptr;
            for (auto const& switch_case : action.switch_cases) {
                if (switch_case.is_default) {
                    default_case = &switch_case;
                    continue;
                }
                if (!switch_case.value) {
                    reason_out = "condition_missing";
                    return false;
                }
                ++stats.condition_count;
                if (!add_budget(stats, 3, reason_out)) return false;
                if (!validate_actions(switch_case.actions, in_loop, depth + 1, loop_slots, stats, reason_out)) {
                    return false;
                }
                has_case = true;
            }

            if (default_case) {
                if (!add_budget(stats, 2, reason_out)) return false;
                if (!validate_actions(default_case->actions, in_loop, depth + 1, loop_slots, stats, reason_out)) {
                    return false;
                }
            } else if (!has_case) {
                reason_out = "condition_missing";
                return false;
            }
            continue;
        }

        if (action.type == RhsActionType::FOR) {
            if (loop_slots > RhsMirFrame::kMaxLoopSlots - 2) {
                reason_out = "rhs_loop_nesting_limit_exceeded";
                return false;
            }
            ++stats.command_count;
            if (!add_budget(stats, 5, reason_out)) return false;
            if (!validate_actions(action.body_actions, true, depth + 1, loop_slots + 2, stats, reason_out)) {
                return false;
            }
            continue;
        }

        if (action.type == RhsActionType::WHILE) {
            if (!action.condition) {
                reason_out = "condition_missing";
                return false;
            }
            if (action.max_iterations <= 0) {
                reason_out = "while_limit_invalid";
                return false;
            }
            if (loop_slots > RhsMirFrame::kMaxLoopSlots - 1) {
                reason_out = "rhs_loop_nesting_limit_exceeded";
                return false;
            }
            ++stats.command_count;
            ++stats.condition_count;
            if (!add_budget(stats, 3, reason_out)) return false;
            if (!validate_actions(action.body_actions, true, depth + 1, loop_slots + 1, stats, reason_out)) {
                return false;
            }
            continue;
        }

        if (action.type == RhsActionType::BREAK || action.type == RhsActionType::CONTINUE) {
            if (!in_loop) {
                reason_out = "control_flow_unsupported";
                return false;
            }
            if (!add_budget(stats, 1, reason_out)) return false;
            continue;
        }

        reason_out = "control_flow_unsupported";
        return false;
    }

    return true;
}

class RuleMirCompiler {
public:
    RuleMirCompiler(MIR_context_t ctx,
                    std::size_t rule_index,
                    RhsCompiledCommandProgram& program)
        : ctx_(ctx), program_(program) {
        std::string func_name = "rhs_rule_" + std::to_string(rule_index);
        MIR_type_t result = MIR_T_I64;
        MIR_var_t argument{};
        argument.type = MIR_T_P;
        argument.name = "frame";
        function_ = MIR_new_func_arr(ctx_, func_name.c_str(), 1, &result, 1, &argument);
        frame_ = MIR_reg(ctx_, "frame", function_->u.func);
        tmp_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "tmp");
        tmp2_ = MIR_new_func_reg(ctx_, function_->u.func, MIR_T_I64, "tmp2");
        while_limit_exceeded_ = MIR_new_label(ctx_);
    }

    MIR_item_t compile(std::vector<CompiledAction> const& root_actions) {
        auto dispatch = MIR_new_label(ctx_);
        auto start = MIR_new_label(ctx_);
        continuations_.push_back(start);
        jump(dispatch);
        mark(start);

        (void)emit_actions(root_actions);

        emit(MIR_RET, imm(static_cast<int64_t>(RhsMirStatus::Done)));
        mark(while_limit_exceeded_);
        emit(MIR_RET, imm(static_cast<int64_t>(RhsMirStatus::WhileLimitExceeded)));

        mark(dispatch);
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
    struct LoopTarget {
        MIR_label_t continue_label;
        MIR_label_t break_label;
        std::size_t outer_scope_depth;
    };

    MIR_op_t reg(MIR_reg_t value) { return MIR_new_reg_op(ctx_, value); }
    MIR_op_t imm(int64_t value) { return MIR_new_int_op(ctx_, value); }
    MIR_op_t label(MIR_label_t value) { return MIR_new_label_op(ctx_, value); }
    MIR_op_t frame_i64(std::size_t offset) {
        return MIR_new_mem_op(ctx_, MIR_T_I64, static_cast<MIR_disp_t>(offset), frame_, 0, 1);
    }
    MIR_op_t continuation() { return frame_i64(offsetof(RhsMirFrame, continuation)); }
    MIR_op_t request() { return frame_i64(offsetof(RhsMirFrame, request)); }
    MIR_op_t index_field() { return frame_i64(offsetof(RhsMirFrame, index)); }
    MIR_op_t arg_field() { return frame_i64(offsetof(RhsMirFrame, arg)); }
    MIR_op_t flag_field() { return frame_i64(offsetof(RhsMirFrame, flag)); }
    MIR_op_t counter(std::size_t slot) {
        return frame_i64(offsetof(RhsMirFrame, counters) + slot * sizeof(int64_t));
    }

    template <class... Operands>
    void emit(MIR_insn_code_t code, Operands... operands) {
        std::array<MIR_op_t, sizeof...(operands)> args{operands...};
        MIR_append_insn(ctx_, function_, MIR_new_insn_arr(ctx_, code, args.size(), args.data()));
    }

    void mark(MIR_label_t point) { MIR_append_insn(ctx_, function_, point); }
    void jump(MIR_label_t point) { emit(MIR_JMP, label(point)); }

    void host_request(RhsHostRequest req, int64_t idx, MIR_op_t arg) {
        auto resume = MIR_new_label(ctx_);
        int64_t const next_cont = static_cast<int64_t>(continuations_.size());
        continuations_.push_back(resume);
        emit(MIR_MOV, continuation(), imm(next_cont));
        emit(MIR_MOV, request(), imm(static_cast<int64_t>(req)));
        emit(MIR_MOV, index_field(), imm(idx));
        emit(MIR_MOV, arg_field(), arg);
        emit(MIR_RET, imm(static_cast<int64_t>(RhsMirStatus::HostRequest)));
        mark(resume);
    }

    void emit_scoped_block(std::vector<CompiledAction> const& actions) {
        if (actions.empty()) {
            return;
        }
        bool const needs_scope = block_has_script_call(actions);
        if (needs_scope) {
            host_request(RhsHostRequest::EnterScope, 0, imm(0));
            ++scope_depth_;
        }
        bool const terminated = emit_actions(actions);
        if (needs_scope) {
            --scope_depth_;
            if (!terminated) {
                host_request(RhsHostRequest::PopScopes, 1, imm(0));
            }
        }
    }

    // Returns true if control unconditionally exits the block (via break/continue).
    bool emit_actions(std::vector<CompiledAction> const& actions) {
        for (CompiledAction const& action : actions) {
            if (is_linear_command_action(action)) {
                int64_t const cmd_idx = static_cast<int64_t>(program_.commands.size());
                program_.commands.push_back(&action);
                host_request(RhsHostRequest::ExecCommand, cmd_idx, imm(0));
                continue;
            }

            if (action.type == RhsActionType::IF) {
                int64_t const cond_idx = static_cast<int64_t>(program_.conditions.size());
                program_.conditions.push_back(action.condition.get());
                host_request(RhsHostRequest::EvalCondition, cond_idx, imm(0));

                auto else_label = MIR_new_label(ctx_);
                auto end_label = MIR_new_label(ctx_);
                emit(MIR_MOV, reg(tmp_), flag_field());
                emit(MIR_BF, label(else_label), reg(tmp_));
                emit_scoped_block(action.then_actions);
                jump(end_label);
                mark(else_label);
                emit_scoped_block(action.else_actions);
                mark(end_label);
                continue;
            }

            if (action.type == RhsActionType::SWITCH) {
                int64_t const sw_idx = static_cast<int64_t>(program_.switch_actions.size());
                program_.switch_actions.push_back(&action);
                host_request(RhsHostRequest::EvalSwitchExpr, sw_idx, imm(0));

                auto end_label = MIR_new_label(ctx_);
                std::vector<std::pair<std::size_t, MIR_label_t>> case_targets;
                case_targets.reserve(action.switch_cases.size());
                SwitchCase const* default_case = nullptr;

                for (std::size_t case_idx = 0; case_idx < action.switch_cases.size(); ++case_idx) {
                    auto const& switch_case = action.switch_cases[case_idx];
                    if (switch_case.is_default) {
                        default_case = &switch_case;
                        continue;
                    }
                    auto body_label = MIR_new_label(ctx_);
                    case_targets.emplace_back(case_idx, body_label);
                    host_request(RhsHostRequest::EvalSwitchCase, sw_idx, imm(static_cast<int64_t>(case_idx)));
                    emit(MIR_MOV, reg(tmp_), flag_field());
                    emit(MIR_BT, label(body_label), reg(tmp_));
                }

                if (default_case != nullptr) {
                    emit_scoped_block(default_case->actions);
                }
                jump(end_label);

                for (auto const& target : case_targets) {
                    mark(target.second);
                    emit_scoped_block(action.switch_cases[target.first].actions);
                    jump(end_label);
                }

                mark(end_label);
                continue;
            }

            if (action.type == RhsActionType::FOR) {
                int64_t const for_idx = static_cast<int64_t>(program_.for_actions.size());
                program_.for_actions.push_back(&action);

                std::size_t const idx_slot = next_loop_slot_;
                std::size_t const cnt_slot = next_loop_slot_ + 1;
                next_loop_slot_ += 2;

                auto for_iter = MIR_new_label(ctx_);
                auto for_step = MIR_new_label(ctx_);
                auto for_exit = MIR_new_label(ctx_);
                auto for_end = MIR_new_label(ctx_);

                host_request(RhsHostRequest::EnterFor, for_idx, imm(0));
                emit(MIR_MOV, reg(tmp_), flag_field());
                emit(MIR_BLE, label(for_end), reg(tmp_), imm(0));
                emit(MIR_MOV, counter(cnt_slot), reg(tmp_));
                emit(MIR_MOV, counter(idx_slot), imm(0));

                mark(for_iter);
                emit(MIR_MOV, reg(tmp_), counter(idx_slot));
                host_request(RhsHostRequest::BindForItem, 0, reg(tmp_));

                loop_stack_.push_back(LoopTarget{for_step, for_exit, scope_depth_});
                emit_scoped_block(action.body_actions);
                loop_stack_.pop_back();

                mark(for_step);
                emit(MIR_MOV, reg(tmp_), counter(idx_slot));
                emit(MIR_ADD, reg(tmp_), reg(tmp_), imm(1));
                emit(MIR_MOV, counter(idx_slot), reg(tmp_));
                emit(MIR_MOV, reg(tmp2_), counter(cnt_slot));
                emit(MIR_BLT, label(for_iter), reg(tmp_), reg(tmp2_));

                mark(for_exit);
                host_request(RhsHostRequest::ExitFor, 0, imm(0));
                mark(for_end);

                next_loop_slot_ -= 2;
                continue;
            }

            if (action.type == RhsActionType::WHILE) {
                int64_t const cond_idx = static_cast<int64_t>(program_.conditions.size());
                program_.conditions.push_back(action.condition.get());

                std::size_t const iter_slot = next_loop_slot_;
                next_loop_slot_ += 1;

                auto while_cond = MIR_new_label(ctx_);
                auto while_end = MIR_new_label(ctx_);

                emit(MIR_MOV, counter(iter_slot), imm(0));
                mark(while_cond);
                host_request(RhsHostRequest::EvalCondition, cond_idx, imm(1));
                emit(MIR_MOV, reg(tmp_), flag_field());
                emit(MIR_BF, label(while_end), reg(tmp_));

                emit(MIR_MOV, reg(tmp_), counter(iter_slot));
                emit(MIR_BGE, label(while_limit_exceeded_), reg(tmp_), imm(action.max_iterations));
                emit(MIR_ADD, reg(tmp_), reg(tmp_), imm(1));
                emit(MIR_MOV, counter(iter_slot), reg(tmp_));

                loop_stack_.push_back(LoopTarget{while_cond, while_end, scope_depth_});
                emit_scoped_block(action.body_actions);
                loop_stack_.pop_back();

                jump(while_cond);
                mark(while_end);

                next_loop_slot_ -= 1;
                continue;
            }

            if (action.type == RhsActionType::BREAK || action.type == RhsActionType::CONTINUE) {
                auto const& target = loop_stack_.back();
                if (scope_depth_ > target.outer_scope_depth) {
                    int64_t const pop_count = static_cast<int64_t>(scope_depth_ - target.outer_scope_depth);
                    host_request(RhsHostRequest::PopScopes, pop_count, imm(0));
                }
                jump(action.type == RhsActionType::BREAK ? target.break_label : target.continue_label);
                return true;
            }
        }
        return false;
    }

    MIR_context_t ctx_;
    RhsCompiledCommandProgram& program_;
    MIR_item_t function_ = nullptr;
    MIR_reg_t frame_ = 0;
    MIR_reg_t tmp_ = 0;
    MIR_reg_t tmp2_ = 0;
    MIR_label_t while_limit_exceeded_ = nullptr;
    std::vector<MIR_label_t> continuations_;
    std::vector<LoopTarget> loop_stack_;
    std::size_t scope_depth_ = 0;
    std::size_t next_loop_slot_ = 0;
};

} // namespace

RhsBackendPlan::RhsBackendPlan() = default;
RhsBackendPlan::~RhsBackendPlan() = default;

std::unique_ptr<RhsBackendPlan> RhsBackendPlan::compile(std::vector<ParsedRule> const& rules) {
    auto plan = std::unique_ptr<RhsBackendPlan>(new RhsBackendPlan());

    plan->coverages_.reserve(rules.size());
    plan->command_programs_.reserve(rules.size());

    std::vector<std::size_t> valid_rule_indices;
    valid_rule_indices.reserve(rules.size());

    for (std::size_t index = 0; index < rules.size(); ++index) {
        auto const& rule = rules[index];
        RhsBackendCoverage coverage;
        coverage.rule_index = index;
        coverage.rule_name = rule.name;
        coverage.action_count = rule.compiled_actions.size();

        if (rule.rhs_code.empty() || rule.compiled_actions.empty()) {
            plan->coverages_.push_back(std::move(coverage));
            plan->command_programs_.push_back(nullptr);
            continue;
        }

        ValidationStats stats;
        std::string reason;
        if (!validate_actions(rule.compiled_actions, false, 0, 0, stats, reason)) {
            coverage.compile_failed = true;
            if (!reason.empty()) {
                add_unique_reason(coverage.lowering_errors, reason.c_str());
            }
            add_unique_reason(coverage.lowering_errors, "rhs_lowering_failed");
            plan->coverages_.push_back(std::move(coverage));
            plan->command_programs_.push_back(nullptr);
            continue;
        }

        coverage.has_program = true;
        coverage.command_count = stats.command_count;
        coverage.condition_count = stats.condition_count;
        plan->coverages_.push_back(std::move(coverage));
        plan->command_programs_.push_back(std::make_unique<RhsCompiledCommandProgram>());
        valid_rule_indices.push_back(index);
    }

    if (valid_rule_indices.empty()) {
        return plan;
    }

    // Compile all valid rules into one KB-scoped MIR module and generator context.
    plan->mir_state_ = std::make_unique<MirState>();
    MIR_context_t ctx = plan->mir_state_->context;
    MIR_module_t module = MIR_new_module(ctx, "rulesforge_rhs");

    std::vector<std::pair<std::size_t, MIR_item_t>> compiled_funcs;
    compiled_funcs.reserve(valid_rule_indices.size());
    for (std::size_t index : valid_rule_indices) {
        RuleMirCompiler compiler(ctx, index, *plan->command_programs_[index]);
        compiled_funcs.emplace_back(index, compiler.compile(rules[index].compiled_actions));
    }

    MIR_finish_module(ctx);
    MIR_load_module(ctx, module);
    MIR_gen_init(ctx);
    plan->mir_state_->generator = true;
    MIR_link(ctx, MIR_set_gen_interface, nullptr);

    for (auto const& [index, func] : compiled_funcs) {
        void* native_entry = MIR_gen(ctx, func);
        if (!native_entry) {
            plan->coverages_[index].has_program = false;
            plan->coverages_[index].compile_failed = true;
            add_unique_reason(plan->coverages_[index].lowering_errors, "mir_codegen_failed");
            plan->command_programs_[index].reset();
            continue;
        }
        plan->command_programs_[index]->entry = reinterpret_cast<RhsMirEntry>(native_entry);
    }

    return plan;
}

RhsCompiledCommandProgram const* RhsBackendPlan::command_program_for_rule(std::size_t rule_index) const {
    if (rule_index >= command_programs_.size()) {
        return nullptr;
    }
    return command_programs_[rule_index].get();
}

RhsBackendPlanSummary RhsBackendPlan::summary() const {
    RhsBackendPlanSummary result;
    result.rule_coverage_count = coverages_.size();

    for (auto const& coverage : coverages_) {
        if (coverage.has_program) {
            ++result.compiled_rule_count;
        } else if (coverage.compile_failed) {
            ++result.compile_error_rule_count;
        }
        result.command_count += coverage.command_count;
        result.condition_count += coverage.condition_count;
        for (auto const& reason : coverage.lowering_errors) {
            if (std::find(result.lowering_errors.begin(), result.lowering_errors.end(), reason)
                == result.lowering_errors.end()) {
                result.lowering_errors.push_back(reason);
            }
        }
    }

    return result;
}

std::string RhsBackendPlan::format_summary() const {
    auto const s = summary();
    std::ostringstream out;
    out << "RHS plan summary: rules=" << s.rule_coverage_count
        << ", compiled_rules=" << s.compiled_rule_count
        << ", compile_error_rules=" << s.compile_error_rule_count
        << ", commands=" << s.command_count
        << ", conditions=" << s.condition_count
        << ", lowering_errors=";
    if (s.lowering_errors.empty()) {
        out << "none";
    } else {
        for (std::size_t index = 0; index < s.lowering_errors.size(); ++index) {
            if (index != 0) out << "|";
            out << s.lowering_errors[index];
        }
    }
    return out.str();
}

std::string RhsBackendPlan::format_debug_dump() const {
    std::ostringstream out;
    out << format_summary() << "\n";
    out << "RHS plan coverage:\n";
    if (coverages_.empty()) {
        out << "  none\n";
        return out.str();
    }

    for (auto const& coverage : coverages_) {
        out << "  rule[" << coverage.rule_index << "] \"" << coverage.rule_name << "\""
            << ": compiled=" << (coverage.has_program ? "true" : "false")
            << ", actions=" << coverage.action_count
            << ", commands=" << coverage.command_count
            << ", conditions=" << coverage.condition_count
            << ", lowering_errors=";
        if (coverage.lowering_errors.empty()) {
            out << "none";
        } else {
            for (std::size_t index = 0; index < coverage.lowering_errors.size(); ++index) {
                if (index != 0) out << "|";
                out << coverage.lowering_errors[index];
            }
        }
        out << "\n";
    }

    return out.str();
}

} // namespace rulesforge
