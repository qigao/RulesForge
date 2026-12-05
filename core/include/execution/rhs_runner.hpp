#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

namespace rulesforge {

enum class RhsHostRequest : int64_t;
using RhsRequestHandler = std::function<int32_t(RhsHostRequest, int64_t)>;

// Runs an already bound RHS. The handler is borrowed for this synchronous call.
class RhsRunner {
public:
    virtual ~RhsRunner() = default;
    virtual void execute(std::size_t rule, RhsRequestHandler const& request) = 0;
};

} // namespace rulesforge
