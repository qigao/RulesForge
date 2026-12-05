#pragma once

#include <cstdint>
#include <iosfwd>
#include <vector>

struct ParsedRule;

namespace rulesforge {

// Writes freestanding C for the fixed RHS plan and returns its plan fingerprint.
uint64_t write_rhs_wasm_c(std::ostream& output, std::vector<ParsedRule> const& rules);

} // namespace rulesforge
