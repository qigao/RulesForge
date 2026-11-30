#include "decision_table_compiler.hpp"
#include "decision_table_converter.hpp"
#include "rfl_parser_impl.hpp"
#include <stdexcept>

parser_state DecisionTableCompiler::compile(DecisionTable const& table,
                                            std::string const& source_name,
                                            std::vector<StructuredError>& errors) {
    std::string generated;
    try {
        DecisionTableConverter converter(table);
        generated = converter.generate_drl();
    } catch (std::invalid_argument const& error) {
        errors.push_back({.file_name = source_name, .message = error.what()});
        return {};
    }
    return rfl_parse_lemon(generated, source_name, errors);
}
