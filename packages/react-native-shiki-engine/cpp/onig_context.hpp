#ifndef ONIG_CONTEXT_HPP
#define ONIG_CONTEXT_HPP

#include <cstdint>
#include <memory>
#include <vector>

#include "onig_regex.h"
#include "oniguruma.h"

struct CachedRegex {
  regex_t* regex = nullptr;
  size_t memory_size = 0;
  bool has_g_anchor = false;

  CachedRegex() = default;
  explicit CachedRegex(regex_t* r, size_t bytes, bool g_anchor)
    : regex(r), memory_size(bytes), has_g_anchor(g_anchor) {}

  ~CachedRegex() {
    if (regex) {
      onig_free(regex);
      regex = nullptr;
    }
  }

  CachedRegex(const CachedRegex&) = delete;
  CachedRegex& operator=(const CachedRegex&) = delete;
};

struct PatternSearch {
  OnigRegion* region = nullptr;
  uint64_t string_id = 0;
  int start_pos = 0;
  int match_pos = ONIG_MISMATCH;
};

struct OnigContext {
  std::vector<std::shared_ptr<CachedRegex>> patterns;
  std::vector<int> pattern_indices;
  OnigRegSet* regset = nullptr;
  std::vector<PatternSearch> searches;
  std::vector<int> last_captures;
  OnigResult last_result{};
};

#endif  // ONIG_CONTEXT_HPP
