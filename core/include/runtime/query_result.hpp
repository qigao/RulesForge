#ifndef QUERY_RESULT_HPP
#define QUERY_RESULT_HPP

#include "model/fact.hpp"

#include <cmath>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

class KnowledgeBase;

struct QueryRow {
  std::vector<QueryValue> values;
};

class QueryResultRow {
public:
  QueryResultRow(std::vector<std::string> const& columns, QueryRow const& row)
      : columns_(columns), row_(row) {}

  std::optional<Fact*> get(std::string_view binding) const {
    if (auto const* cell = find(binding)) {
      if (auto const* fact = std::get_if<Fact*>(cell)) return *fact;
    }
    return std::nullopt;
  }

  QueryValue const& at(std::size_t column) const { return row_.values.at(column); }

  std::optional<ConstraintValue> getValue(std::string_view binding) const {
    if (auto const* cell = find(binding)) {
      if (auto const* value = std::get_if<ConstraintValue>(cell)) return *value;
    }
    return std::nullopt;
  }

  template <ConstraintValueMember T>
  std::optional<T> getFieldAs(std::string const& binding, std::string const& field_name) const;

private:
  QueryValue const* find(std::string_view binding) const {
    if (binding.starts_with('$')) binding.remove_prefix(1);
    for (std::size_t i = 0; i < columns_.size(); ++i) {
      auto name = std::string_view(columns_[i]);
      if (name.starts_with('$')) name.remove_prefix(1);
      if (name == binding) return &row_.values[i];
    }
    return nullptr;
  }

  std::vector<std::string> const& columns_;
  QueryRow const& row_;
};

class QueryResultIterator {
public:
  using iterator_category = std::forward_iterator_tag;
  using value_type = QueryResultRow;
  using difference_type = std::ptrdiff_t;
  using pointer = QueryResultRow*;
  using reference = QueryResultRow;

  QueryResultIterator(std::vector<QueryRow>::const_iterator current,
                      std::vector<std::string> const& columns)
      : current_(current), columns_(&columns) {}
  reference operator*() const { return {*columns_, *current_}; }
  QueryResultIterator& operator++() {
    ++current_;
    return *this;
  }
  bool operator!=(QueryResultIterator const& other) const { return current_ != other.current_; }

private:
  std::vector<QueryRow>::const_iterator current_;
  std::vector<std::string> const* columns_;
};

class QueryResult {
public:
  QueryResult(std::vector<std::string> columns, std::vector<QueryRow> rows,
              std::shared_ptr<KnowledgeBase const> kb)
      : columns_(std::move(columns)), rows_(std::move(rows)), kb_(std::move(kb)) {}

  static QueryResult error(std::string message) {
    QueryResult result;
    result.success_ = false;
    result.error_message_ = std::move(message);
    return result;
  }

  bool success() const { return success_; }
  std::string const& error_message() const { return error_message_; }
  std::size_t size() const { return rows_.size(); }
  bool empty() const { return rows_.empty(); }
  std::vector<std::string> const& columns() const { return columns_; }

  QueryResultRow at(std::size_t row) const { return QueryResultRow(columns_, rows_.at(row)); }

  std::optional<QueryResultRow> first() const {
    if (empty()) return std::nullopt;
    return QueryResultRow(columns_, rows_.front());
  }

  QueryResultRow single() const {
    if (size() != 1) {
      throw std::runtime_error("QueryResult::single() requires exactly one row, got " +
                               std::to_string(size()));
    }
    return QueryResultRow(columns_, rows_.front());
  }

  std::vector<Fact*> getColumn(std::string const& binding) const {
    std::vector<Fact*> facts;
    for (auto row : *this) {
      if (auto fact = row.get(binding)) facts.push_back(*fact);
    }
    return facts;
  }

  template <ConstraintValueMember T>
  std::vector<T> getColumnFieldAs(std::string const& binding, std::string const& field_name) const;

  QueryResultIterator begin() const { return QueryResultIterator(rows_.cbegin(), columns_); }
  QueryResultIterator end() const { return QueryResultIterator(rows_.cend(), columns_); }

private:
  friend class QueryCallNode;
  QueryResult() = default;
  std::vector<std::string> columns_;
  std::vector<QueryRow> rows_;
  std::shared_ptr<KnowledgeBase const> kb_;
  bool success_ = true;
  std::string error_message_;
};

template <ConstraintValueMember T>
std::optional<T> QueryResultRow::getFieldAs(std::string const& binding,
                                            std::string const& field_name) const {
  auto fact = get(binding);
  if (!fact) return std::nullopt;
  auto value = (*fact)->get_field(field_name);
  if (!value) return std::nullopt;
  if (auto const* exact = std::get_if<T>(&*value)) return *exact;

  if constexpr (std::is_same_v<T, double>) {
    if (auto const* integer = std::get_if<int64_t>(&*value)) return static_cast<double>(*integer);
  }
  if constexpr (std::is_same_v<T, int64_t>) {
    if (auto const* real = std::get_if<double>(&*value)) {
      constexpr double lower = static_cast<double>(std::numeric_limits<int64_t>::min());
      constexpr double upper = -lower;
      if (*real >= lower && *real < upper && std::trunc(*real) == *real) {
        return static_cast<int64_t>(*real);
      }
    }
  }
  return std::nullopt;
}

template <ConstraintValueMember T>
std::vector<T> QueryResult::getColumnFieldAs(std::string const& binding,
                                             std::string const& field_name) const {
  std::vector<T> values;
  for (auto row : *this) {
    if (auto value = row.getFieldAs<T>(binding, field_name)) values.push_back(*value);
  }
  return values;
}

#endif // QUERY_RESULT_HPP
