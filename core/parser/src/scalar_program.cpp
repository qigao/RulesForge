#include "expression_descriptor.hpp"
#include "model/constraint_types.hpp"
#include "scalar_lexer.hpp"
#include "execution/scalar_function.hpp"
#include "text/scalar_text.hpp"
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace rulesforge {
namespace {
using scalar::Lexeme;
using scalar::Token;
using Descriptor = ExpressionDescriptor;
using Operation = Descriptor::ScalarOp;
using Node = Descriptor::ScalarNode;
using Syntax = Descriptor::ScalarSyntax;
} // namespace

std::string scalar::decode_string(std::string_view token) {
    auto raw = token.substr(1, token.size() - 2);
    OwnedText owner;
    size_t begin = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '\\') continue;
        owner.append(raw.substr(begin, i - begin));
        char value = raw[++i]; // Lexer admits a character after each backslash.
        switch (value) {
            case 'n': value = '\n'; break;
            case 'r': value = '\r'; break;
            case 't': value = '\t'; break;
            case '\\': case '"': break;
            default: throw std::invalid_argument("Unsupported scalar string escape");
        }
        owner.append(std::string_view(&value, 1));
        begin = i + 1;
    }
    owner.append(raw.substr(begin));
    return std::string(owner.view());
}

namespace {

// Adapt already-tokenized RFL to the scalar token vocabulary.
class RflScalarReader {
public:
    RflScalarReader(std::span<RflToken const> tokens, size_t& position)
        : tokens_(tokens), position_(position) {}

    Token next() {
        position_ = cursor_;
        auto const& raw = tokens_[cursor_];
        if (raw.type == TokenType::TK_EOF) return {Lexeme::End, {}};
        // Charge raw expression tokens, not unrelated tokens later in the rule.
        if (raw.text.size() > Descriptor::max_source_bytes - bytes_)
            throw std::length_error("Scalar expression source limit exceeded");
        bytes_ += raw.text.size();
        ++cursor_;
        auto emit = [&](Lexeme kind) { return Token{kind, raw.text, raw.line, raw.column}; };
        switch (raw.type) {
            case TokenType::TK_INTEGER:
            case TokenType::TK_DOUBLE: return emit(Lexeme::Number);
            case TokenType::TK_STRING: return emit(Lexeme::String);
            case TokenType::TK_VARIABLE: return emit(Lexeme::Variable);
            case TokenType::TK_IDENTIFIER: return emit(Lexeme::Identifier);
            case TokenType::TK_TRUE: return {Lexeme::Identifier, "true"};
            case TokenType::TK_FALSE: return {Lexeme::Identifier, "false"};
            case TokenType::TK_PLUS: return emit(Lexeme::Plus);
            case TokenType::TK_MINUS: return emit(Lexeme::Minus);
            case TokenType::TK_STAR: return emit(Lexeme::Star);
            case TokenType::TK_SLASH: return emit(Lexeme::Slash);
            case TokenType::TK_BANG: return emit(Lexeme::Not);
            case TokenType::TK_AND_AND: return emit(Lexeme::And);
            case TokenType::TK_OR_OR: return emit(Lexeme::Or);
            case TokenType::TK_EQ: return emit(Lexeme::EQ);
            case TokenType::TK_NE: return emit(Lexeme::NE);
            case TokenType::TK_GT: return emit(Lexeme::GT);
            case TokenType::TK_GE: return emit(Lexeme::GE);
            case TokenType::TK_LT: return emit(Lexeme::LT);
            case TokenType::TK_LE: return emit(Lexeme::LE);
            case TokenType::TK_LPAREN: return emit(Lexeme::Open);
            case TokenType::TK_RPAREN: return emit(Lexeme::Close);
            case TokenType::TK_COMMA: return emit(Lexeme::Comma);
            case TokenType::TK_DOT: return emit(Lexeme::Dot);
            case TokenType::TK_OPTIONAL_DOT: return emit(Lexeme::SafeDot);
            case TokenType::TK_LBRACKET: return emit(Lexeme::LeftIndex);
            case TokenType::TK_RBRACKET: return emit(Lexeme::RightIndex);
            default:
                // Existing LHS words can be contextual field identifiers.
                if (raw.type >= TokenType::TK_RULE && raw.type <= TokenType::TK_LENGTH
                    && raw.text.find('-') == std::string_view::npos)
                    return emit(Lexeme::Identifier);
                return emit(Lexeme::Invalid);
        }
    }

private:
    std::span<RflToken const> tokens_;
    size_t& position_;
    size_t cursor_ = 0, bytes_ = 0;
};

template<class Reader>
class Parser {
    Reader& reader_;
    Descriptor::Scope scope_;
    Token token_;
    Syntax syntax_;
    size_t nesting_ = 0;
    void next() { token_ = reader_.next(); }
    void expect(Lexeme kind) {
        if (token_.kind != kind) throw std::invalid_argument("Unexpected scalar expression token");
        next();
    }
    size_t add(Node node) {
        if (syntax_.nodes.size() == Descriptor::max_operations || node.depth > Descriptor::max_depth)
            throw std::length_error("Scalar expression operation/depth limit exceeded");
        syntax_.nodes.push_back(std::move(node));
        return syntax_.nodes.size() - 1;
    }
    size_t literal(ConstraintValue value) {
        Node node{Operation::Literal};
        node.literal = std::move(value);
        return add(std::move(node));
    }
    static int precedence(Lexeme kind) {
        switch (kind) {
            case Lexeme::Or: return 1;
            case Lexeme::And: return 2;
            case Lexeme::EQ: case Lexeme::NE: case Lexeme::GT:
            case Lexeme::GE: case Lexeme::LT: case Lexeme::LE: return 3;
            case Lexeme::Plus: case Lexeme::Minus: return 4;
            case Lexeme::Star: case Lexeme::Slash: return 5;
            default: return 0;
        }
    }
    static Operation operation(Lexeme kind) {
        switch (kind) {
            case Lexeme::Plus: return Operation::Add;
            case Lexeme::Minus: return Operation::Sub;
            case Lexeme::Star: return Operation::Mul;
            case Lexeme::Slash: return Operation::Div;
            case Lexeme::And: return Operation::And;
            case Lexeme::Or: return Operation::Or;
            default: return Operation::Compare;
        }
    }
    static CompareOp comparison(Lexeme kind) {
        switch (kind) {
            case Lexeme::EQ: return CompareOp::EQ;
            case Lexeme::NE: return CompareOp::NE;
            case Lexeme::GT: return CompareOp::GT;
            case Lexeme::GE: return CompareOp::GE;
            case Lexeme::LT: return CompareOp::LT;
            case Lexeme::LE: return CompareOp::LE;
            default: throw std::logic_error("Invalid scalar comparison token");
        }
    }
    size_t variable(std::string_view name, bool bound) {
        Descriptor::Variable access;
        access.name = name;
        if (bound) access.binding = name;
        while (token_.kind == Lexeme::Dot || token_.kind == Lexeme::SafeDot ||
               token_.kind == Lexeme::LeftIndex) {
            if (token_.kind == Lexeme::Dot || token_.kind == Lexeme::SafeDot) {
                bool const safe = token_.kind == Lexeme::SafeDot;
                if (safe && bound && access.name == access.binding)
                    throw std::invalid_argument("Null-safe access requires an explicit field");
                next();
                if (token_.kind != Lexeme::Identifier)
                    throw std::invalid_argument("Expected scalar field name");
                access.name.append(safe ? "?." : ".").append(token_.text);
                next();
            } else {
                next();
                access.name.append("[");
                bool negative = token_.kind == Lexeme::Minus;
                if (negative) {
                    access.name.append("-");
                    next();
                }
                if (token_.kind != Lexeme::Number && (negative || token_.kind != Lexeme::String))
                    throw std::invalid_argument("Expected scalar field index");
                access.name.append(token_.text).append("]");
                next();
                expect(Lexeme::RightIndex);
            }
        }
        auto dot = access.name.find('.');
        if (bound && dot == std::string::npos && access.name.find('[') != std::string::npos)
            throw std::invalid_argument("Indexing requires an explicit scalar field");
        access.field = bound ? (dot == std::string::npos ? "this" : access.name.substr(dot + 1)) : access.name;
        access.path = parse_field_path(access.field);
        size_t ordinal = 0;
        for (; ordinal < syntax_.names.size(); ++ordinal)
            if (syntax_.names[ordinal] == access.name) break;
        if (ordinal == syntax_.names.size()) {
            if (ordinal == Descriptor::max_variables)
                throw std::length_error("Scalar expression variable limit exceeded");
            access.ordinal = ordinal;
            syntax_.names.push_back(access.name);
            syntax_.variables.push_back(std::move(access));
        }
        Node node{Operation::Variable};
        node.argument = ordinal;
        return add(std::move(node));
    }
    size_t enum_member(Token first) {
        EnumMemberReference member{std::string(first.text), first.line, first.column};
        do {
            next();
            if (token_.kind != Lexeme::Identifier)
                throw std::invalid_argument("Expected a name after '.' in enum reference");
            member.name.append(".").append(token_.text);
            next();
        } while (token_.kind == Lexeme::Dot);
        Node node{Operation::EnumMember};
        node.argument = syntax_.enum_members.size();
        syntax_.enum_members.push_back(std::move(member));
        return add(std::move(node));
    }
    size_t primary() {
        if (token_.kind == Lexeme::Open) {
            next();
            auto index = expression(1);
            expect(Lexeme::Close);
            return index;
        }
        if (token_.kind == Lexeme::Variable) {
            auto name = token_.text;
            next();
            return variable(name, true);
        }
        if (token_.kind == Lexeme::Number) {
            auto number = parse_scalar_number(token_.text);
            if (!number) throw std::invalid_argument("Invalid scalar number");
            next();
            return literal(std::move(*number));
        }
        if (token_.kind == Lexeme::String) {
            auto value = scalar::decode_string(token_.text);
            next();
            return literal(std::move(value));
        }
        if (token_.kind != Lexeme::Identifier)
            throw std::invalid_argument("Expected scalar expression operand");
        auto first = token_;
        auto name = first.text;
        next();
        if constexpr (std::is_same_v<Reader, RflScalarReader>) {
            if (scope_ != Descriptor::Scope::CandidateFields && token_.kind == Lexeme::Dot)
                return enum_member(first);
        }
        if (name == "true") return literal(true);
        if (name == "false") return literal(false);
        if (name == "nil") return literal(NilValue{});
        if (name == "pi") return literal(3.14159265358979323846);
        if (scope_ != Descriptor::Scope::Lexical && token_.kind != Lexeme::Open)
            return variable(name, false);
        if constexpr (std::is_same_v<Reader, RflScalarReader>) {
            if (token_.kind != Lexeme::Open)
                throw std::invalid_argument("Expected a qualified enum member or scalar function call");
        }
        auto function = parse_scalar_function(name);
        expect(Lexeme::Open);
        std::array<size_t, 2> args{};
        size_t count = 0;
        if (token_.kind != Lexeme::Close) {
            for (;;) {
                if (count == args.size())
                    throw std::invalid_argument("Scalar function argument count mismatch");
                args[count++] = expression(1);
                if (token_.kind != Lexeme::Comma) break;
                next();
            }
        }
        expect(Lexeme::Close);
        if (count != scalar_function_arity(function))
            throw std::invalid_argument("Scalar function argument count mismatch");
        Node node{Operation::Function, args[0], count == 2 ? args[1] : args[0]};
        node.argument = static_cast<size_t>(function);
        node.depth = 1 + std::max(syntax_.nodes[node.left].depth, syntax_.nodes[node.right].depth);
        return add(std::move(node));
    }
    size_t unary() {
        if (++nesting_ > Descriptor::max_depth)
            throw std::length_error("Scalar expression nesting limit exceeded");
        struct Depth { size_t& value; ~Depth() { --value; } } depth{nesting_};
        auto kind = token_.kind;
        if (kind != Lexeme::Plus && kind != Lexeme::Minus && kind != Lexeme::Not)
            return primary();
        next();
        // INT64_MIN must not first become an overflowing positive integer.
        if (kind == Lexeme::Minus && token_.kind == Lexeme::Number) {
            auto value = parse_scalar_number("-" + std::string(token_.text));
            if (!value) throw std::invalid_argument("Invalid negative scalar number");
            next();
            return literal(std::move(*value));
        }
        size_t child = unary();
        Node node{kind == Lexeme::Minus ? Operation::Neg :
                  kind == Lexeme::Plus ? Operation::Plus : Operation::Not, child};
        node.depth = syntax_.nodes[child].depth + 1;
        return add(std::move(node));
    }
    size_t expression(int minimum) {
        size_t left = unary();
        while (precedence(token_.kind) >= minimum) {
            auto kind = token_.kind;
            auto rank = precedence(kind);
            next();
            size_t right = expression(rank + 1);
            Node node{operation(kind), left, right};
            if (node.operation == Operation::Compare)
                node.argument = static_cast<size_t>(comparison(kind));
            node.depth = 1 + std::max(syntax_.nodes[left].depth, syntax_.nodes[right].depth);
            left = add(std::move(node));
        }
        return left;
    }
public:
    explicit Parser(Reader& reader, Descriptor::Scope scope = Descriptor::Scope::Lexical)
        : reader_(reader), scope_(scope) { next(); }
    Syntax parse(bool require_end) {
        syntax_.root = expression(1);
        if (require_end && token_.kind != Lexeme::End)
            throw std::invalid_argument("Trailing scalar expression input");
        return std::move(syntax_);
    }
};

enum Kind : uint8_t { Integer, Unsigned, Number, Boolean, Other };
struct EvalSlot {
    Kind kind = Other;
    int64_t integer = 0;
    double number = 0.0;
    ConstraintValue const* original = nullptr;
};

void pack_numeric(EvalSlot& slot, int64_t value) noexcept {
    slot.kind = Integer;
    slot.integer = value;
    slot.number = static_cast<double>(value);
}
void pack_numeric(EvalSlot& slot, uint64_t value) noexcept {
    slot.kind = Unsigned;
    slot.integer = std::bit_cast<int64_t>(value);
    slot.number = static_cast<double>(value);
}
void pack_numeric(EvalSlot& slot, double value) {
    if (!std::isfinite(value)) throw std::domain_error("Non-finite scalar input");
    slot.kind = Number;
    slot.number = value;
}
EvalSlot pack(ConstraintValue const& value) {
    EvalSlot slot;
    slot.original = &value;
    if (auto v = std::get_if<int64_t>(&value)) pack_numeric(slot, *v);
    else if (auto v = std::get_if<uint64_t>(&value)) pack_numeric(slot, *v);
    else if (auto v = std::get_if<double>(&value)) pack_numeric(slot, *v);
    else if (auto v = std::get_if<DurationValue>(&value)) pack_numeric(slot, v->milliseconds);
    else if (auto v = std::get_if<bool>(&value)) { slot.kind = Boolean; slot.integer = *v ? 1 : 0; }
    return slot;
}
ConstraintValue unpack(EvalSlot const& slot) {
    if (slot.original) return *slot.original;
    switch (slot.kind) {
        case Integer: return slot.integer;
        case Unsigned: return std::bit_cast<uint64_t>(slot.integer);
        case Number: return slot.number;
        case Boolean: return slot.integer != 0;
        default: throw std::logic_error("Invalid scalar bytecode output");
    }
}
bool slot_truth(EvalSlot const& slot) {
    if (slot.kind == Integer || slot.kind == Unsigned || slot.kind == Boolean)
        return slot.integer != 0;
    if (slot.kind == Number) return std::fpclassify(slot.number) != FP_ZERO;
    return Descriptor::truthy(*slot.original);
}
bool ordered(CompareOp operation, int order) {
    switch (operation) {
        case CompareOp::EQ: return order == 0;
        case CompareOp::NE: return order != 0;
        case CompareOp::GT: return order > 0;
        case CompareOp::GE: return order >= 0;
        case CompareOp::LT: return order < 0;
        case CompareOp::LE: return order <= 0;
        default: throw std::logic_error("Invalid scalar comparison operation");
    }
}
int numeric_order(EvalSlot const& left, EvalSlot const& right) noexcept {
    auto integer_double = [](EvalSlot const& integer, double number) noexcept {
        if (integer.kind == Integer) {
            constexpr double lower = -9223372036854775808.0, upper = 9223372036854775808.0;
            if (number < lower) return 1;
            if (number >= upper) return -1;
            auto truncated = static_cast<int64_t>(number);
            if (integer.integer != truncated) return integer.integer < truncated ? -1 : 1;
            return number > static_cast<double>(truncated) ? -1 :
                   number < static_cast<double>(truncated) ? 1 : 0;
        }
        constexpr double upper = 18446744073709551616.0;
        if (number < 0) return 1;
        if (number >= upper) return -1;
        auto truncated = static_cast<uint64_t>(number);
        auto value = std::bit_cast<uint64_t>(integer.integer);
        if (value != truncated) return value < truncated ? -1 : 1;
        return number > static_cast<double>(truncated) ? -1 : 0;
    };
    if (left.kind == Number && right.kind != Number) return -integer_double(right, left.number);
    if (right.kind == Number && left.kind != Number) return integer_double(left, right.number);
    if (left.kind == Number)
        return left.number < right.number ? -1 : left.number > right.number ? 1 : 0;
    if (left.kind == Integer && right.kind == Integer)
        return left.integer < right.integer ? -1 : left.integer > right.integer ? 1 : 0;
    if (left.kind == Integer && left.integer < 0) return -1;
    if (right.kind == Integer && right.integer < 0) return 1;
    auto a = std::bit_cast<uint64_t>(left.integer), b = std::bit_cast<uint64_t>(right.integer);
    return a < b ? -1 : a > b ? 1 : 0;
}
EvalSlot eval_compare(CompareOp op, EvalSlot const& left, EvalSlot const& right) {
    bool result;
    if (left.kind <= Number && right.kind <= Number) {
        result = ordered(op, numeric_order(left, right));
    } else {
        std::optional<ConstraintValue> left_value, right_value;
        if (!left.original) left_value = unpack(left);
        if (!right.original) right_value = unpack(right);
        auto const& lv = left.original ? *left.original : *left_value;
        auto const& rv = right.original ? *right.original : *right_value;
        if (auto enumeration = compare_enum_operands(op, lv, rv)) {
            result = *enumeration;
        } else {
            ScalarTextView lt(lv), rt(rv);
            if (lt && rt) result = ordered(op, lt->compare(*rt));
            else if (op == CompareOp::EQ || op == CompareOp::NE) {
                bool equal = ConstraintValueEquals{}(lv, rv);
                result = op == CompareOp::EQ ? equal : !equal;
            } else result = false;
        }
    }
    return EvalSlot{Boolean, result ? 1 : 0, 0.0, nullptr};
}

enum class BytecodeOp : uint8_t {
    LoadLiteral,
    LoadVariable,
    Add,
    Sub,
    Mul,
    Div,
    Neg,
    Plus,
    Not,
    TestAndJumpIfFalse,
    TestAndJumpIfTrue,
    SetBoolFromSlot,
    Compare,
    CallFunction,
};

struct BytecodeInsn {
    BytecodeOp op = BytecodeOp::LoadLiteral;
    uint8_t subop = 0;
    uint16_t dst = 0;
    uint16_t a = 0;
    uint16_t b = 0;
};
static_assert(sizeof(BytecodeInsn) == 8);

struct ScalarBytecodeProgram {
    std::vector<BytecodeInsn> instructions;
    std::vector<EvalSlot> literals;
    uint16_t root_slot = 0;
    uint16_t slot_count = 0;
    bool compiled = false;

    void compile(Syntax const& syntax) {
        instructions.clear();
        literals.clear();
        instructions.reserve(syntax.nodes.size() + 4);
        slot_count = static_cast<uint16_t>(syntax.nodes.size());
        root_slot = static_cast<uint16_t>(syntax.root);
        emit_node(syntax, syntax.root);
        compiled = true;
    }

private:
    void emit_node(Syntax const& syntax, size_t index) {
        auto const& node = syntax.nodes[index];
        uint16_t const dst = static_cast<uint16_t>(index);
        switch (node.operation) {
            case Operation::Literal: {
                uint16_t const lit_idx = static_cast<uint16_t>(literals.size());
                literals.push_back(pack(node.literal));
                instructions.push_back({BytecodeOp::LoadLiteral, 0, dst, lit_idx, 0});
                return;
            }
            case Operation::Variable:
                instructions.push_back({BytecodeOp::LoadVariable, 0, dst,
                                        static_cast<uint16_t>(node.argument), 0});
                return;
            case Operation::And:
            case Operation::Or: {
                emit_node(syntax, node.left);
                size_t const branch_pc = instructions.size();
                instructions.push_back({
                    node.operation == Operation::And
                        ? BytecodeOp::TestAndJumpIfFalse
                        : BytecodeOp::TestAndJumpIfTrue,
                    0, dst, static_cast<uint16_t>(node.left), 0});
                emit_node(syntax, node.right);
                instructions.push_back({BytecodeOp::SetBoolFromSlot, 0, dst,
                                        static_cast<uint16_t>(node.right), 0});
                instructions[branch_pc].b = static_cast<uint16_t>(instructions.size());
                return;
            }
            case Operation::Not:
                emit_node(syntax, node.left);
                instructions.push_back({BytecodeOp::Not, 0, dst,
                                        static_cast<uint16_t>(node.left), 0});
                return;
            case Operation::Neg:
                emit_node(syntax, node.left);
                instructions.push_back({BytecodeOp::Neg, 0, dst,
                                        static_cast<uint16_t>(node.left), 0});
                return;
            case Operation::Plus:
                emit_node(syntax, node.left);
                instructions.push_back({BytecodeOp::Plus, 0, dst,
                                        static_cast<uint16_t>(node.left), 0});
                return;
            case Operation::Add:
            case Operation::Sub:
            case Operation::Mul:
            case Operation::Div:
            case Operation::Compare:
            case Operation::Function: {
                emit_node(syntax, node.left);
                if (node.right != node.left) emit_node(syntax, node.right);
                BytecodeOp op = BytecodeOp::Add;
                uint8_t subop = 0;
                switch (node.operation) {
                    case Operation::Add: op = BytecodeOp::Add; break;
                    case Operation::Sub: op = BytecodeOp::Sub; break;
                    case Operation::Mul: op = BytecodeOp::Mul; break;
                    case Operation::Div: op = BytecodeOp::Div; break;
                    case Operation::Compare:
                        op = BytecodeOp::Compare;
                        subop = static_cast<uint8_t>(node.argument);
                        break;
                    case Operation::Function:
                        op = BytecodeOp::CallFunction;
                        subop = static_cast<uint8_t>(node.argument);
                        break;
                    default: break;
                }
                instructions.push_back({op, subop, dst,
                                        static_cast<uint16_t>(node.left),
                                        static_cast<uint16_t>(node.right)});
                return;
            }
            case Operation::EnumMember:
                throw std::logic_error("Scalar expression has unresolved enum members");
        }
    }
};
} // namespace

struct ExpressionDescriptor::Impl {
    Syntax syntax;
    ScalarBytecodeProgram bytecode;
    explicit Impl(Syntax parsed)
        : syntax(std::move(parsed)) {
        if (syntax.enum_members.empty()) generate();
    }
    void generate() {
        bytecode.compile(syntax);
    }
};
ExpressionDescriptor::ExpressionDescriptor(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
std::shared_ptr<ExpressionDescriptor> ExpressionDescriptor::compile_required(std::string const& source) {
    if (source.empty()) throw std::invalid_argument("Empty expression");
    if (source.size() > max_source_bytes) throw std::length_error("Scalar expression source limit exceeded");
    scalar::Lexer lexer(source);
    auto syntax = Parser(lexer).parse(true);
    syntax.source = source;
    return compile_syntax(std::move(syntax));
}

ExpressionDescriptor::ScalarSyntax ExpressionDescriptor::parse_tokens(
    std::span<RflToken const> tokens, size_t& consumed, Scope scope) {
    RflScalarReader reader(tokens, consumed);
    auto syntax = Parser(reader, scope).parse(false);
    // Keep diagnostic text only. No consumer parses this representation.
    for (size_t i = 0; i < consumed; ++i) {
        if (i) syntax.source.push_back(' ');
        syntax.source.append(tokens[i].text);
    }
    if (syntax.source.size() > max_source_bytes)
        throw std::length_error("Scalar expression source limit exceeded");
    return syntax;
}

ScalarArgument ExpressionDescriptor::lower_argument(ScalarSyntax syntax) {
    auto& root = syntax.nodes[syntax.root];
    if (root.operation == ScalarOp::Literal)
        return std::move(root.literal);
    if (root.operation == ScalarOp::Variable) {
        auto& variable = syntax.variables[root.argument];
        return ScalarReference{std::move(variable.binding), std::move(variable.field)};
    }
    return compile_syntax(std::move(syntax));
}

std::shared_ptr<ExpressionDescriptor> ExpressionDescriptor::compile_syntax(ScalarSyntax syntax) {
    auto impl = std::make_shared<Impl>(std::move(syntax));
    return std::shared_ptr<ExpressionDescriptor>(new ExpressionDescriptor(std::move(impl)));
}
std::shared_ptr<ExpressionDescriptor> ExpressionDescriptor::compile(std::string const& source,
                                                                   std::string* error) {
    try {
        auto program = compile_required(source);
        if (error) error->clear();
        return program;
    } catch (std::logic_error const& failure) {
        if (error) *error = failure.what();
        return nullptr;
    }
}
std::vector<std::string> const& ExpressionDescriptor::variables() const { return impl_->syntax.names; }
std::string const& ExpressionDescriptor::expression_string() const { return impl_->syntax.source; }
void ExpressionDescriptor::bind_rhs_variable(size_t ordinal, BindingAddress address) {
    impl_->syntax.variables.at(ordinal).rhs_address = address;
}
void ExpressionDescriptor::bind_lhs_variable(size_t ordinal, ScalarReference reference) {
    impl_->syntax.variables.at(ordinal).lhs_reference = std::move(reference);
}
bool ExpressionDescriptor::resolve_enum_members(
    std::function<std::optional<EnumValue>(EnumMemberReference const&)> const& resolve) {
    auto& syntax = impl_->syntax;
    if (syntax.enum_members.empty()) return true;
    std::vector<EnumValue> values;
    values.reserve(syntax.enum_members.size());
    for (auto const& member : syntax.enum_members) {
        auto value = resolve(member);
        if (!value) return false;
        values.push_back(std::move(*value));
    }
    for (auto& node : syntax.nodes) {
        if (node.operation != ScalarOp::EnumMember) continue;
        node.literal = std::move(values[node.argument]);
        node.operation = ScalarOp::Literal;
        node.argument = 0;
    }
    syntax.enum_members.clear();
    impl_->generate();
    return true;
}
ExpressionDescriptor::ScalarAstView ExpressionDescriptor::inspect_ast() const {
    ScalarAstView view;
    view.variables = &impl_->syntax.variables;
    view.root = impl_->syntax.root;
    view.nodes.reserve(impl_->syntax.nodes.size());
    for (auto const& n : impl_->syntax.nodes) {
        ScalarNodeView nv;
        nv.op = n.operation;
        nv.left = n.left;
        nv.right = n.right;
        nv.argument = n.argument;
        nv.literal = &n.literal;
        view.nodes.push_back(nv);
    }
    return view;
}
size_t ExpressionDescriptor::structural_hash() const {
    auto const& syntax = impl_->syntax;
    size_t h = syntax.root;
    auto combine = [&](size_t value) { h ^= value + 0x9e3779b9 + (h << 6) + (h >> 2); };
    for (auto const& variable : syntax.variables) {
        combine(std::hash<std::string>{}(variable.name));
        combine(variable.lhs_reference.has_value());
        if (variable.lhs_reference) {
            combine(variable.lhs_reference->declaration_id.has_value());
            combine(std::hash<std::string>{}(variable.lhs_reference->field));
        }
    }
    for (auto const& member : syntax.enum_members)
        combine(std::hash<std::string>{}(member.name));
    for (auto const& node : syntax.nodes) {
        combine(static_cast<size_t>(node.operation));
        combine(node.left);
        combine(node.right);
        combine(node.argument);
        if (node.operation == ScalarOp::Literal) {
            combine(node.literal.index());
            if (auto number = std::get_if<double>(&node.literal))
                combine(std::hash<uint64_t>{}(std::bit_cast<uint64_t>(*number)));
            else combine(ConstraintValueHasher{}(node.literal));
        }
    }
    return h;
}

bool ExpressionDescriptor::structurally_equal(ExpressionDescriptor const& other) const {
    if (impl_ == other.impl_) return true;
    auto const& a = impl_->syntax;
    auto const& b = other.impl_->syntax;
    if (a.root != b.root || a.names != b.names || a.enum_members != b.enum_members ||
        a.nodes.size() != b.nodes.size())
        return false;
    for (size_t i = 0; i < a.variables.size(); ++i) {
        auto const& x = a.variables[i].lhs_reference;
        auto const& y = b.variables[i].lhs_reference;
        if (x.has_value() != y.has_value() || (x && !x->same_shape(*y)))
            return false;
    }
    for (size_t i = 0; i < a.nodes.size(); ++i) {
        auto const& x = a.nodes[i];
        auto const& y = b.nodes[i];
        if (x.operation != y.operation || x.left != y.left || x.right != y.right ||
            x.argument != y.argument) return false;
        if (x.operation == ScalarOp::Literal) {
            if (x.literal.index() != y.literal.index()) return false;
            if (auto number = std::get_if<double>(&x.literal)) {
                if (std::bit_cast<uint64_t>(*number) !=
                    std::bit_cast<uint64_t>(std::get<double>(y.literal))) return false;
            } else if (!ConstraintValueEquals{}(x.literal, y.literal)) return false;
        }
    }
    return true;
}

std::optional<ConstraintValue> ExpressionDescriptor::evaluate(Resolver resolver, void* context) const {
    auto const& bc = impl_->bytecode;
    if (!bc.compiled) throw std::logic_error("Scalar expression has unresolved enum members");
    auto const& variables = impl_->syntax.variables;
    if (!resolver && !variables.empty())
        throw std::invalid_argument("Scalar expression requires a variable resolver");

    EvalSlot slots[max_operations];
    uint64_t loaded_mask = 0;
    EvalSlot cached_vars[max_variables];
    std::array<std::optional<ConstraintValue>, 8> inline_values;
    std::vector<std::optional<ConstraintValue>> heap_values;
    if (variables.size() > inline_values.size()) {
        heap_values.resize(variables.size());
    }
    auto value_slot = [&](size_t ordinal) -> std::optional<ConstraintValue>& {
        return variables.size() <= inline_values.size() ? inline_values[ordinal] : heap_values[ordinal];
    };

    auto const* code = bc.instructions.data();
    size_t const code_size = bc.instructions.size();
    auto const* lits = bc.literals.data();

    for (size_t pc = 0; pc < code_size; ) {
        auto const insn = code[pc++];
        switch (insn.op) {
            case BytecodeOp::LoadLiteral:
                slots[insn.dst] = lits[insn.a];
                break;
            case BytecodeOp::LoadVariable: {
                uint64_t const bit = uint64_t{1} << insn.a;
                if ((loaded_mask & bit) != 0) {
                    slots[insn.dst] = cached_vars[insn.a];
                } else {
                    auto& holder = value_slot(insn.a);
                    holder = resolver(context, variables[insn.a]);
                    if (!holder) return std::nullopt;
                    auto packed = pack(*holder);
                    cached_vars[insn.a] = packed;
                    loaded_mask |= bit;
                    slots[insn.dst] = packed;
                }
                break;
            }
            case BytecodeOp::TestAndJumpIfFalse: {
                bool const flag = slot_truth(slots[insn.a]);
                slots[insn.dst] = EvalSlot{Boolean, flag ? 1 : 0, 0.0, nullptr};
                if (!flag) pc = insn.b;
                break;
            }
            case BytecodeOp::TestAndJumpIfTrue: {
                bool const flag = slot_truth(slots[insn.a]);
                slots[insn.dst] = EvalSlot{Boolean, flag ? 1 : 0, 0.0, nullptr};
                if (flag) pc = insn.b;
                break;
            }
            case BytecodeOp::SetBoolFromSlot:
                slots[insn.dst] = EvalSlot{Boolean, slot_truth(slots[insn.a]) ? 1 : 0, 0.0, nullptr};
                break;
            case BytecodeOp::Not:
                slots[insn.dst] = EvalSlot{Boolean, slot_truth(slots[insn.a]) ? 0 : 1, 0.0, nullptr};
                break;
            case BytecodeOp::Neg:
            case BytecodeOp::Plus: {
                auto const& src = slots[insn.a];
                if (src.kind > Number)
                    throw std::invalid_argument("Scalar arithmetic requires numeric operands");
                if (src.kind == Integer) {
                    int64_t val = src.integer;
                    if (insn.op == BytecodeOp::Neg) {
                        if (__builtin_sub_overflow(int64_t{0}, src.integer, &val))
                            throw std::overflow_error("Scalar integer arithmetic overflow");
                    }
                    slots[insn.dst] = EvalSlot{Integer, val, static_cast<double>(val), nullptr};
                } else {
                    double const val = insn.op == BytecodeOp::Neg ? -src.number : src.number;
                    slots[insn.dst] = EvalSlot{Number, 0, val, nullptr};
                }
                break;
            }
            case BytecodeOp::Add:
            case BytecodeOp::Sub:
            case BytecodeOp::Mul:
            case BytecodeOp::Div: {
                auto const& left = slots[insn.a];
                auto const& right = slots[insn.b];
                if (left.kind > Number || right.kind > Number)
                    throw std::invalid_argument("Scalar arithmetic requires numeric operands");
                if (insn.op != BytecodeOp::Div && left.kind == Integer && right.kind == Integer) {
                    int64_t res = 0;
                    bool overflowed = false;
                    if (insn.op == BytecodeOp::Add)
                        overflowed = __builtin_add_overflow(left.integer, right.integer, &res);
                    else if (insn.op == BytecodeOp::Sub)
                        overflowed = __builtin_sub_overflow(left.integer, right.integer, &res);
                    else
                        overflowed = __builtin_mul_overflow(left.integer, right.integer, &res);
                    if (overflowed)
                        throw std::overflow_error("Scalar integer arithmetic overflow");
                    slots[insn.dst] = EvalSlot{Integer, res, static_cast<double>(res), nullptr};
                } else {
                    double res = 0.0;
                    if (insn.op == BytecodeOp::Div) {
                        if (right.number == 0.0)
                            throw std::domain_error("Scalar division by zero");
                        res = left.number / right.number;
                    } else if (insn.op == BytecodeOp::Add) {
                        res = left.number + right.number;
                    } else if (insn.op == BytecodeOp::Sub) {
                        res = left.number - right.number;
                    } else {
                        res = left.number * right.number;
                    }
                    if (!std::isfinite(res))
                        throw std::domain_error("Non-finite scalar arithmetic result");
                    slots[insn.dst] = EvalSlot{Number, 0, res, nullptr};
                }
                break;
            }
            case BytecodeOp::Compare:
                slots[insn.dst] = eval_compare(static_cast<CompareOp>(insn.subop),
                                               slots[insn.a], slots[insn.b]);
                break;
            case BytecodeOp::CallFunction: {
                auto const fn = static_cast<ScalarFunction>(insn.subop);
                auto const arity = scalar_function_arity(fn);
                auto const& left = slots[insn.a];
                auto const& right = slots[insn.b];
                if (left.kind > Number || (arity == 2 && right.kind > Number))
                    throw std::invalid_argument("Scalar function requires numeric operands");
                std::array<double, 2> args{left.number, right.number};
                double const res = apply_scalar_function(fn, std::span<double const>(args.data(), arity));
                slots[insn.dst] = EvalSlot{Number, 0, res, nullptr};
                break;
            }
        }
    }
    return unpack(slots[bc.root_slot]);
}
bool ExpressionDescriptor::truthy(ConstraintValue const& value) {
    if (auto v = std::get_if<bool>(&value)) return *v;
    if (auto v = std::get_if<int64_t>(&value)) return *v != 0;
    if (auto v = std::get_if<uint64_t>(&value)) return *v != 0;
    if (auto v = std::get_if<double>(&value)) return std::fpclassify(*v) != FP_ZERO;
    if (auto v = std::get_if<DurationValue>(&value)) return v->milliseconds != 0;
    if (auto v = std::get_if<std::string>(&value)) return !v->empty() && *v != "false" && *v != "0";
    return !std::holds_alternative<NilValue>(value);
}
} // namespace rulesforge
