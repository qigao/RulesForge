#include "execution/rhs_backend_plan.hpp"

#include <mir.h>

#include <array>
#include <limits>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace rulesforge {
namespace {

using Labels = std::unordered_map<MIR_label_t, std::size_t>;

constexpr std::array frame_offsets{
    offsetof(RhsMirFrame, continuation), offsetof(RhsMirFrame, request),
    offsetof(RhsMirFrame, index), offsetof(RhsMirFrame, flag),
};

class RhsCWriter {
public:
    RhsCWriter(std::ostream& out, MIR_context_t ctx, MIR_func_t func)
        : out_(out), frame_(MIR_reg(ctx, "frame", func)), tmp_(MIR_reg(ctx, "tmp", func)) {
        for (auto insn = DLIST_HEAD(MIR_insn_t, func->insns); insn;
             insn = DLIST_NEXT(MIR_insn_t, insn)) {
            if (insn->code == MIR_LABEL) labels_.emplace(insn, labels_.size());
            if (insn->code == MIR_BF) has_branch_ = true;
        }
    }

    void write(MIR_func_t func, std::size_t rule) {
        out_ << "static int64_t rhs_rule_" << rule << "(int64_t *frame) {\n";
        if (has_branch_) out_ << "    int64_t tmp;\n";
        for (auto insn = DLIST_HEAD(MIR_insn_t, func->insns); insn;
             insn = DLIST_NEXT(MIR_insn_t, insn)) {
            auto const* op = insn->ops;
            switch (insn->code) {
                case MIR_LABEL:
                    out_ << 'l' << labels_.at(insn) << ":\n";
                    break;
                case MIR_JMP:
                    out_ << "    ";
                    jump(op[0]);
                    break;
                case MIR_BF:
                    out_ << "    if (!";
                    value(op[1]);
                    out_ << ") ";
                    jump(op[0]);
                    break;
                case MIR_MOV:
                    out_ << "    ";
                    storage(op[0]);
                    out_ << " = ";
                    value(op[1]);
                    out_ << ";\n";
                    break;
                case MIR_RET:
                    out_ << "    return ";
                    value(op[0]);
                    out_ << ";\n";
                    break;
                case MIR_SWITCH:
                    out_ << "    switch (";
                    value(op[0]);
                    out_ << ") {\n";
                    for (unsigned i = 1; i < insn->nops; ++i) {
                        out_ << "        case " << i - 1 << ": ";
                        jump(op[i]);
                    }
                    out_ << "        default: return -1;\n    }\n";
                    break;
                default:
                    throw std::runtime_error("Unsupported RHS MIR instruction for Wasm: " +
                                             std::to_string(insn->code));
            }
        }
        out_ << "}\n\n";
    }

private:
    void jump(MIR_op_t const& op) {
        if (op.mode != MIR_OP_LABEL) throw std::logic_error("Expected RHS MIR label");
        out_ << "goto l" << labels_.at(op.u.label) << ";\n";
    }

    void storage(MIR_op_t const& op) {
        if (op.mode == MIR_OP_REG && op.u.reg == tmp_) {
            out_ << "tmp";
            return;
        }
        if (op.mode == MIR_OP_MEM && op.u.mem.type == MIR_T_I64 && op.u.mem.base == frame_ &&
            op.u.mem.index == 0 && op.u.mem.disp >= 0) {
            for (std::size_t i = 0; i < frame_offsets.size(); ++i) {
                if (static_cast<std::size_t>(op.u.mem.disp) == frame_offsets[i]) {
                    out_ << "frame[" << i << ']';
                    return;
                }
            }
        }
        throw std::runtime_error("Unsupported RHS MIR storage operand for Wasm");
    }

    void value(MIR_op_t const& op) {
        if (op.mode == MIR_OP_INT && op.u.i >= 0) {
            out_ << "INT64_C(" << op.u.i << ')';
        } else {
            storage(op);
        }
    }

    std::ostream& out_;
    MIR_reg_t frame_;
    MIR_reg_t tmp_;
    Labels labels_;
    bool has_branch_ = false;
};

} // namespace

uint64_t write_rhs_mir_module_c(std::ostream& output, MIR_context_t ctx,
                                std::vector<std::pair<std::size_t, MIR_item_t>> const& funcs) {
    std::ostringstream out;
    out << "#include <stdint.h>\n\n";
    for (auto const& [index, item] : funcs) {
        if (index > std::numeric_limits<int32_t>::max()) {
            throw std::length_error("Rule index exceeds the Wasm RHS interface");
        }
        RhsCWriter(out, ctx, item->u.func).write(item->u.func, index);
    }
    out << R"c(#if defined(__wasm__)
__attribute__((import_module("rulesforge"), import_name("request")))
#endif
extern int32_t rulesforge_rhs_request(int32_t request, int32_t index);

#if defined(__wasm__)
__attribute__((export_name("rulesforge_rhs_execute")))
#endif
int32_t rulesforge_rhs_execute(int32_t rule) {
    int64_t (*step)(int64_t *);
    switch (rule) {
)c";
    for (auto const& entry : funcs) {
        auto const index = entry.first;
        out << "        case " << index << ": step = rhs_rule_" << index << "; break;\n";
    }
    out << R"c(        default: return -2;
    }
    int64_t frame[4] = {0};
    for (;;) {
        int64_t status = step(frame);
)c";
    out << "        if (status == " << static_cast<int64_t>(RhsMirStatus::Done)
        << ") return 0;\n"
        << "        if (status != " << static_cast<int64_t>(RhsMirStatus::HostRequest)
        << ") return -1;\n";
    out << R"c(        int32_t result = rulesforge_rhs_request((int32_t) frame[1], (int32_t) frame[2]);
        if (result == 0) {
            frame[3] = 0;
            continue;
        }
)c";
    out << "        if (frame[1] != " << static_cast<int64_t>(RhsHostRequest::EvalCondition)
        << " || result != 1) return -1;\n";
    out << R"c(        frame[3] = 1;
    }
}
)c";
    // FNV-1a identifies the deterministic control-flow plan of a trusted deployment.
    uint64_t fingerprint = UINT64_C(14695981039346656037);
    for (unsigned char byte : out.view()) {
        fingerprint ^= byte;
        fingerprint *= UINT64_C(1099511628211);
    }
    output << out.view() << R"c(
#if defined(__wasm__)
__attribute__((export_name("rulesforge_rhs_plan_id")))
#endif
uint64_t rulesforge_rhs_plan_id(void) { return UINT64_C()c"
           << fingerprint << "); }\n";
    return fingerprint;
}

} // namespace rulesforge
