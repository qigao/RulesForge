#include "execution/rhs_backend_plan.hpp"
#include "execution/rhs_wasm_codegen.hpp"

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
#include <stdexcept>
#include <string>
#include <vector>

namespace rulesforge {

uint64_t write_rhs_mir_module_c(std::ostream&, MIR_context_t,
                                std::vector<std::pair<std::size_t, MIR_item_t>> const&);

struct RhsBackendPlan::WasmOutput {
    std::ostream& source;
    uint64_t fingerprint = 0;
};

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
            return false;
    }
    return false;
}

bool block_has_script_call(std::vector<CompiledAction> const& actions) {
    return std::any_of(actions.begin(), actions.end(), [](CompiledAction const& action) {
        return action.type == RhsActionType::CALL || block_has_script_call(action.then_actions) ||
               block_has_script_call(action.else_actions);
    });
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
                      std::size_t depth,
                      ValidationStats& stats,
                      std::string& reason_out) {
    if (depth > kRhsMaxNestingDepth) {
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
            if (!validate_actions(action.then_actions, depth + 1, stats, reason_out)) {
                return false;
            }
            if (!validate_actions(action.else_actions, depth + 1, stats, reason_out)) {
                return false;
            }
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
    }

    MIR_item_t compile(std::vector<CompiledAction> const& root_actions) {
        auto dispatch = MIR_new_label(ctx_);
        auto start = MIR_new_label(ctx_);
        continuations_.push_back(start);
        jump(dispatch);
        mark(start);

        emit_actions(root_actions);

        emit(MIR_RET, imm(static_cast<int64_t>(RhsMirStatus::Done)));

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
    MIR_op_t reg(MIR_reg_t value) { return MIR_new_reg_op(ctx_, value); }
    MIR_op_t imm(int64_t value) { return MIR_new_int_op(ctx_, value); }
    MIR_op_t label(MIR_label_t value) { return MIR_new_label_op(ctx_, value); }
    MIR_op_t frame_i64(std::size_t offset) {
        return MIR_new_mem_op(ctx_, MIR_T_I64, static_cast<MIR_disp_t>(offset), frame_, 0, 1);
    }
    MIR_op_t continuation() { return frame_i64(offsetof(RhsMirFrame, continuation)); }
    MIR_op_t request() { return frame_i64(offsetof(RhsMirFrame, request)); }
    MIR_op_t index_field() { return frame_i64(offsetof(RhsMirFrame, index)); }
    MIR_op_t flag_field() { return frame_i64(offsetof(RhsMirFrame, flag)); }

    template <class... Operands>
    void emit(MIR_insn_code_t code, Operands... operands) {
        std::array<MIR_op_t, sizeof...(operands)> args{operands...};
        MIR_append_insn(ctx_, function_, MIR_new_insn_arr(ctx_, code, args.size(), args.data()));
    }

    void mark(MIR_label_t point) { MIR_append_insn(ctx_, function_, point); }
    void jump(MIR_label_t point) { emit(MIR_JMP, label(point)); }

    void host_request(RhsHostRequest req, int64_t idx) {
        auto resume = MIR_new_label(ctx_);
        int64_t const next_cont = static_cast<int64_t>(continuations_.size());
        continuations_.push_back(resume);
        emit(MIR_MOV, continuation(), imm(next_cont));
        emit(MIR_MOV, request(), imm(static_cast<int64_t>(req)));
        emit(MIR_MOV, index_field(), imm(idx));
        emit(MIR_RET, imm(static_cast<int64_t>(RhsMirStatus::HostRequest)));
        mark(resume);
    }

    void emit_scoped_block(std::vector<CompiledAction> const& actions) {
        bool const needs_scope = block_has_script_call(actions);
        if (needs_scope) host_request(RhsHostRequest::EnterScope, 0);
        emit_actions(actions);
        if (needs_scope) host_request(RhsHostRequest::LeaveScope, 0);
    }

    void emit_actions(std::vector<CompiledAction> const& actions) {
        for (CompiledAction const& action : actions) {
            if (is_linear_command_action(action)) {
                int64_t const cmd_idx = static_cast<int64_t>(program_.commands.size());
                program_.commands.push_back(&action);
                host_request(RhsHostRequest::ExecCommand, cmd_idx);
                continue;
            }

            if (action.type == RhsActionType::IF) {
                int64_t const cond_idx = static_cast<int64_t>(program_.conditions.size());
                program_.conditions.push_back(action.condition.get());
                host_request(RhsHostRequest::EvalCondition, cond_idx);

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

        }
    }

    MIR_context_t ctx_;
    RhsCompiledCommandProgram& program_;
    MIR_item_t function_ = nullptr;
    MIR_reg_t frame_ = 0;
    MIR_reg_t tmp_ = 0;
    std::vector<MIR_label_t> continuations_;
};

} // namespace

RhsBackendPlan::RhsBackendPlan() = default;
RhsBackendPlan::~RhsBackendPlan() = default;

std::unique_ptr<RhsBackendPlan> RhsBackendPlan::compile(std::vector<ParsedRule> const& rules) {
    return compile_impl(rules, nullptr);
}

uint64_t write_rhs_wasm_c(std::ostream& output, std::vector<ParsedRule> const& rules) {
    RhsBackendPlan::WasmOutput wasm{output};
    RhsBackendPlan::compile_impl(rules, &wasm);
    return wasm.fingerprint;
}

std::unique_ptr<RhsBackendPlan> RhsBackendPlan::compile_impl(std::vector<ParsedRule> const& rules,
                                                          WasmOutput* wasm) {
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

        if (rule.compiled_actions.empty()) {
            plan->coverages_.push_back(std::move(coverage));
            plan->command_programs_.push_back(nullptr);
            continue;
        }

        ValidationStats stats;
        std::string reason;
        if (!validate_actions(rule.compiled_actions, 0, stats, reason)) {
            if (wasm) {
                throw std::runtime_error("Cannot lower RHS for rule '" + rule.name + "': " + reason);
            }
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
        if (wasm) throw std::runtime_error("The rule pack has no RHS actions");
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
    if (wasm) {
        wasm->fingerprint = write_rhs_mir_module_c(wasm->source, ctx, compiled_funcs);
        return plan;
    }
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
