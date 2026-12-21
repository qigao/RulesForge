#pragma once

#include "execution/rhs_runner.hpp"

#include <memory>
#include <string>

namespace rulesforge::web_editor {

class WasmRhsModule {
public:
    explicit WasmRhsModule(std::string const& path);
    ~WasmRhsModule();

    void verify(uint64_t plan_fingerprint) const;
    // The compile-time module and its bytes must outlive any request runner.
    std::unique_ptr<RhsRunner> create_runner() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace rulesforge::web_editor
