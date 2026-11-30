#pragma once

#include "text/rfl_strings.hpp"
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include "model/fact.hpp"

struct ParsedRule; // Forward declaration

enum class PropagationType { ASSERT, RETRACT, MODIFY };

struct TokenWME {
  TokenWME const *parent;
  Fact const *fact;
  int depth;
  size_t hash;
  bool operator==(TokenWME const &other) const;
};

struct Token {
  TokenWME const *wme;
  PropagationType type = PropagationType::ASSERT;
  Token() = default;
  Token(TokenWME const *w, PropagationType pt);
  Fact const *get_fact() const;
  int get_depth() const;
  std::vector<Fact *> get_facts() const;
  Fact *get_fact_at_depth(int d) const;
};

struct Activation {
  ParsedRule const *rule;
  Token token;
  // Historical field name: a collision-free session identity, never a hash.
  size_t hash_value;
  std::map<std::string, int> const *bindings;
  bool operator<(Activation const &other) const;
};
