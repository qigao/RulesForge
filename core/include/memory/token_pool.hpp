#ifndef TOKEN_POOL_HPP
#define TOKEN_POOL_HPP

#include "model/token.hpp"
#include <functional>
#include <limits>
#include <memory/object_pool.h>
#include <stdexcept>


namespace rulesforge {

/**
 * @brief Object pool for TokenWME allocation
 *
 * Supports individual token deallocation to prevent memory leaks.
 *
 * The configured capacity counts user tokens; the pool reserves one additional
 * slot for its root token.
 */
class TokenPool {
public:
  explicit TokenPool(size_t initial_capacity = 1024) : initial_capacity_(initial_capacity) {
    if (initial_capacity == std::numeric_limits<size_t>::max()) {
      throw std::invalid_argument("TokenPool capacity cannot reserve root token");
    }
    init_pool();
  }

  ~TokenPool() { object_pool_destroy(token_pool_); }

  // Non-copyable
  TokenPool(TokenPool const &) = delete;
  TokenPool &operator=(TokenPool const &) = delete;

  void reset() {
    object_pool_t *replacement = create_pool();
    object_pool_destroy(token_pool_);
    token_pool_ = replacement;
    init_root();
  }

  /**
   * @brief Create a new token
   * @param parent Parent token (nullptr = use root)
   * @param fact Associated fact
   * @return Allocated token
   */
  TokenWME *create_token(TokenWME const *parent, ::Fact const *fact) {
    TokenWME *token = allocate_raw();
    token->parent = parent ? parent : root_;
    token->fact = fact;
    token->depth = token->parent->depth + 1;

    // Compute hash
    size_t h = token->parent->hash;
    size_t fact_h = std::hash<const void *>{}(fact);
    h ^= fact_h + 0x9e3779b9 + (h << 6) + (h >> 2);
    token->hash = h;

    return token;
  }

  /**
   * @brief Destroy a token and return it to the pool
   * @param token Token to destroy (must not be root)
   */
  void destroy_token(TokenWME *token) {
    if (token && token != root_) {
      object_pool_free(token_pool_, token);
    }
  }

  TokenWME const *get_root() const { return root_; }

  /**
   * @brief Get pool statistics
   */
  size_t allocated_count() const { return object_pool_allocated_count(token_pool_); }

  size_t free_count() const { return object_pool_free_count(token_pool_); }

  size_t capacity() const { return object_pool_capacity(token_pool_); }

  size_t peak_usage() const { return object_pool_peak_usage(token_pool_); }

  void reset_stats() { object_pool_reset_stats(token_pool_); }

private:
  object_pool_t *create_pool() const {
    object_pool_config_t config = {.object_size = sizeof(TokenWME),
                                   .initial_capacity = initial_capacity_ + 1,
                                   .max_capacity = 0, // unlimited
                                   .zero_on_alloc = false};
    object_pool_t *pool = object_pool_create(&config);
    if (!pool) {
      throw std::runtime_error("Failed to create token pool");
    }
    return pool;
  }

  void init_pool() {
    token_pool_ = create_pool();
    init_root();
  }

  void init_root() {
    root_ = allocate_raw();
    root_->parent = nullptr;
    root_->fact = nullptr;
    root_->depth = 0;
    root_->hash = 0;
  }

  TokenWME *allocate_raw() {
    void *p = object_pool_alloc(token_pool_);
    if (!p) {
      throw std::bad_alloc();
    }
    // No need for placement new - TokenWME is POD-like
    return static_cast<TokenWME *>(p);
  }

  size_t initial_capacity_;
  object_pool_t *token_pool_;
  TokenWME *root_;
};

} // namespace rulesforge

#endif // TOKEN_POOL_HPP
