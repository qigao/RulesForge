#include "execution/rhs_backend_plan.hpp"

#include <limits>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace rulesforge {
namespace {

void write_rule_function(std::ostream& out,
                         std::size_t rule_index,
                         RhsCompiledCommandProgram const& program) {
    auto const& insns = program.instructions;
    std::vector<bool> is_label(insns.size() + 1, false);
    bool has_cond = false;
    for (auto const& insn : insns) {
        if (insn.op == RhsOp::JumpIfFalse || insn.op == RhsOp::Jump) {
            if (insn.arg <= insns.size()) is_label[insn.arg] = true;
        } else if (insn.op == RhsOp::EvalCondition) {
            has_cond = true;
        }
    }

    out << "static int32_t rhs_rule_" << rule_index << "(void) {\n";
    if (has_cond) {
        out << "    int32_t flag = 0;\n";
    }
    for (std::size_t pc = 0; pc < insns.size(); ++pc) {
        if (is_label[pc]) {
            out << "l" << pc << ":\n";
        }
        auto const& insn = insns[pc];
        switch (insn.op) {
            case RhsOp::ExecCommand:
                out << "    if (rulesforge_rhs_request("
                    << static_cast<int32_t>(RhsHostRequest::ExecCommand)
                    << ", " << insn.arg << ") != 0) return -1;\n";
                break;
            case RhsOp::EvalCondition:
                out << "    flag = rulesforge_rhs_request("
                    << static_cast<int32_t>(RhsHostRequest::EvalCondition)
                    << ", " << insn.arg << ");\n"
                    << "    if (flag != 0 && flag != 1) return -1;\n";
                break;
            case RhsOp::JumpIfFalse:
                out << "    if (!flag) goto l" << insn.arg << ";\n";
                break;
            case RhsOp::Jump:
                out << "    goto l" << insn.arg << ";\n";
                break;
            case RhsOp::EnterScope:
                out << "    if (rulesforge_rhs_request("
                    << static_cast<int32_t>(RhsHostRequest::EnterScope)
                    << ", 0) != 0) return -1;\n";
                break;
            case RhsOp::LeaveScope:
                out << "    if (rulesforge_rhs_request("
                    << static_cast<int32_t>(RhsHostRequest::LeaveScope)
                    << ", 0) != 0) return -1;\n";
                break;
            case RhsOp::Return:
                out << "    return 0;\n";
                break;
        }
    }
    if (is_label[insns.size()]) {
        out << "l" << insns.size() << ":\n"
            << "    return 0;\n";
    }
    out << "}\n\n";
}

} // namespace

uint64_t write_rhs_bytecode_module_c(
    std::ostream& output,
    std::vector<std::pair<std::size_t, RhsCompiledCommandProgram const*>> const& programs) {
    std::ostringstream out;
    out << "#include <stdint.h>\n\n";
    out << R"c(#if defined(__wasm__)
__attribute__((import_module("rulesforge"), import_name("request")))
#endif
extern int32_t rulesforge_rhs_request(int32_t request, int32_t index);

)c";

    for (auto const& [index, program] : programs) {
        if (index > std::numeric_limits<int32_t>::max()) {
            throw std::length_error("Rule index exceeds the Wasm RHS interface");
        }
        write_rule_function(out, index, *program);
    }

    out << R"c(#if defined(__wasm__)
__attribute__((export_name("rulesforge_rhs_execute")))
#endif
int32_t rulesforge_rhs_execute(int32_t rule) {
    switch (rule) {
)c";
    for (auto const& [index, program] : programs) {
        (void)program;
        out << "        case " << index << ": return rhs_rule_" << index << "();\n";
    }
    out << R"c(        default: return -2;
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
