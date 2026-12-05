#include "execution/rhs_wasm_codegen.hpp"
#include "runtime/rfl_source.hpp"
#include "script/script_catalog.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string_view>

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: rhs_wasm_compile <program-bundle.json> <output.c>\n";
        return 2;
    }

    try {
        auto catalog = rulesforge::load_script_catalog(argv[1]);
        std::vector<StructuredError> errors;
        auto state = rulesforge::detail::prepare_rfl_source(catalog->rule_source, catalog->rule_path,
                                                           errors, catalog);
        if (!state) {
            for (auto const& error : errors) std::cerr << error.to_string() << '\n';
            return 1;
        }

        std::ostringstream source;
        rulesforge::write_rhs_wasm_c(source, state->parsed_rules);
        std::string_view path(argv[2]);
        std::ofstream out(std::filesystem::path(std::u8string(path.begin(), path.end())), std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out << source.view();
        out.close();
        return 0;
    } catch (std::exception const& error) {
        std::cerr << "rhs_wasm_compile: " << error.what() << '\n';
        return 1;
    }
}
