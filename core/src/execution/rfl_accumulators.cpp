#include "execution/rfl_accumulators.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace {
std::optional<AccumulatorNumber> read_number(ConstraintValue const& value) {
    if (std::holds_alternative<NilValue>(value)) return std::nullopt;
    if (auto const* integer = std::get_if<int64_t>(&value)) return *integer;
    if (auto const* real = std::get_if<double>(&value); real && std::isfinite(*real)) return *real;
    throw std::domain_error("Aggregate argument requires a finite number");
}

int64_t adjust_integer_sum(int64_t sum, int64_t value, bool reverse) {
    constexpr auto min_value = std::numeric_limits<int64_t>::min();
    constexpr auto max_value = std::numeric_limits<int64_t>::max();
    bool const overflow = reverse
        ? (value > 0 && sum < min_value + value) || (value < 0 && sum > max_value + value)
        : (value > 0 && sum > max_value - value) || (value < 0 && sum < min_value - value);
    if (overflow) throw std::overflow_error("Integer aggregate sum overflows int64");
    return reverse ? sum - value : sum + value;
}

int compare_integer_to_double(int64_t integer, double real) {
    constexpr auto lower = static_cast<double>(std::numeric_limits<int64_t>::min());
    constexpr auto upper = -lower;
    if (real < lower) return 1;
    if (real >= upper) return -1;
    auto const integral = static_cast<int64_t>(real);
    if (integer != integral) return integer < integral ? -1 : 1;
    auto const exact = static_cast<double>(integral);
    return exact < real ? -1 : (exact > real ? 1 : 0);
}
} // namespace

void SumAccumulator::accumulate(ConstraintValue const& value) { adjust(value, false); }
void SumAccumulator::reverse(ConstraintValue const& value) { adjust(value, true); }

void SumAccumulator::adjust(ConstraintValue const& value, bool reverse) {
    auto number = read_number(value);
    if (!number) return;
    if (auto const* integer = std::get_if<int64_t>(&*number)) {
        integer_sum_ = adjust_integer_sum(integer_sum_, *integer, reverse);
        return;
    }

    auto const real = std::get<double>(*number);
    auto const sum = reverse ? real_sum_ - real : real_sum_ + real;
    if (!std::isfinite(sum)) throw std::overflow_error("Floating aggregate sum is not finite");
    if (reverse) {
        if (real_count_ == 0) throw std::logic_error("Cannot remove a missing aggregate value");
        --real_count_;
    } else {
        ++real_count_;
    }
    real_sum_ = real_count_ == 0 ? 0.0 : sum;
}

ConstraintValue SumAccumulator::get_result() const {
    if (real_count_ == 0) return integer_sum_;
    auto const result = real_sum_ + static_cast<double>(integer_sum_);
    if (!std::isfinite(result)) throw std::overflow_error("Floating aggregate sum is not finite");
    return result;
}

void SumAccumulator::clear() {
    integer_sum_ = 0;
    real_sum_ = 0.0;
    real_count_ = 0;
}

void CountAccumulator::accumulate(ConstraintValue const&) {
    count = adjust_integer_sum(count, 1, false);
}

void CountAccumulator::reverse(ConstraintValue const&) {
    if (count == 0) throw std::logic_error("Cannot remove a missing count contribution");
    --count;
}

void AverageAccumulator::accumulate(ConstraintValue const& value) { adjust(value, false); }
void AverageAccumulator::reverse(ConstraintValue const& value) { adjust(value, true); }

void AverageAccumulator::adjust(ConstraintValue const& value, bool reverse) {
    auto number = read_number(value);
    if (!number) return;
    if (reverse && count == 0) throw std::logic_error("Cannot remove a missing average value");
    auto const amount = std::visit([](auto n) { return static_cast<long double>(n); }, *number);
    auto const total = reverse ? sum - amount : sum + amount;
    if (!std::isfinite(total)) throw std::overflow_error("Average accumulator sum is not finite");
    count = adjust_integer_sum(count, 1, reverse);
    sum = count == 0 ? 0.0L : total;
}

ConstraintValue AverageAccumulator::get_result() const {
    if (count == 0) return NilValue{};
    return static_cast<double>(sum / count);
}

void AverageAccumulator::clear() {
    sum = 0.0L;
    count = 0;
}

bool AccumulatorNumberOrder::operator()(AccumulatorNumber const& lhs, AccumulatorNumber const& rhs) const {
    if (auto const* left = std::get_if<int64_t>(&lhs)) {
        if (auto const* right = std::get_if<int64_t>(&rhs)) return *left < *right;
        return compare_integer_to_double(*left, std::get<double>(rhs)) <= 0;
    }
    if (auto const* right = std::get_if<int64_t>(&rhs)) {
        return compare_integer_to_double(*right, std::get<double>(lhs)) > 0;
    }
    return std::get<double>(lhs) < std::get<double>(rhs);
}

template <bool Minimum>
void ExtremumAccumulator<Minimum>::accumulate(ConstraintValue const& value) {
    if (auto number = read_number(value)) values_.insert(*number);
}

template <bool Minimum>
void ExtremumAccumulator<Minimum>::reverse(ConstraintValue const& value) {
    if (auto number = read_number(value)) {
        auto it = values_.find(*number);
        if (it == values_.end()) throw std::logic_error("Cannot remove a missing extremum value");
        values_.erase(it);
    }
}

template <bool Minimum>
ConstraintValue ExtremumAccumulator<Minimum>::get_result() const {
    if (values_.empty()) return NilValue{};
    auto const& number = Minimum ? *values_.begin() : *values_.rbegin();
    return std::visit([](auto n) -> ConstraintValue { return n; }, number);
}

template class ExtremumAccumulator<true>;
template class ExtremumAccumulator<false>;

// Note: The AccumulateNode's non-reversible path handles the logic.
// These methods can be minimal.

void CollectAccumulator::accumulate(ConstraintValue const& value) {
    // No-op. The AccumulateNode itself will store the contributing facts.
}

void CollectAccumulator::reverse(ConstraintValue const& value) {
    // No-op. supports_reverse() is false.
}

// This method is technically no longer called by the special-cased AccumulateNode,
// but we implement it for completeness.
ConstraintValue CollectAccumulator::get_result() const {
    return FactList{};   // Return an empty list
}

void CollectAccumulator::clear() {
    // No-op.
}
