#pragma once

#include "model/value_types.hpp"
#include <data_bind.h>

struct Fact;

namespace rulesforge {

ConstraintValue data_bind_value_to_constraint(DataBindValue const* value, DataBind* codec = nullptr,
                                              std::string const& declared_type = {});
bool populate_fact_from_data_bind_value(Fact& fact, DataBindValue const* value,
                                       DataBind* codec, char const* fact_type);

} // namespace rulesforge
