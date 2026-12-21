#include "onig_regex.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "onig_context.hpp"
#include "platform_memory.hpp"
#include "regex_memory.hpp"

namespace {

constexpr int kRegSetMaxTextLength = 1000;

struct GlobalPatternCache {
  std::mutex mutex;
  std::unordered_map<std::string, std::shared_ptr<CachedRegex>> entries;
  size_t total_bytes = 0;
  size_t max_entries = DEFAULT_MAX_CACHE_ENTRIES;
  size_t max_bytes = 0;
  size_t scanner_count = 0;

  size_t effective_max_bytes() {
    if (max_bytes == 0) {
      max_bytes = default_cache_memory_budget();
    }
    return max_bytes;
  }
};

GlobalPatternCache& cache() {
  static GlobalPatternCache instance;
  return instance;
}

void ensure_onig_initialized() {
  static std::once_flag once;
  std::call_once(once, [] {
    OnigEncodingType* encodings[] = {ONIG_ENCODING_UTF8};
    onig_initialize(encodings, 1);
    onig_set_retry_limit_in_match(10'000'000);
    onig_set_retry_limit_in_search(10'000'000);
    onig_set_match_stack_limit_size(32 * 1024 * 1024);
    onig_set_parse_depth_limit(4096);
  });
}

void trim_unlocked(GlobalPatternCache& g, bool force_all_unused) {
  const size_t byte_limit = g.effective_max_bytes();

  auto over_budget = [&] { return g.entries.size() > g.max_entries || g.total_bytes > byte_limit; };

  if (!force_all_unused && !over_budget()) {
    return;
  }

  std::vector<std::string> unused;
  unused.reserve(g.entries.size());
  for (const auto& [key, value] : g.entries) {
    if (value.use_count() == 1) {
      unused.push_back(key);
    }
  }

  std::sort(unused.begin(), unused.end());

  for (const auto& key : unused) {
    if (!force_all_unused && !over_budget()) {
      break;
    }
    auto it = g.entries.find(key);
    if (it == g.entries.end() || it->second.use_count() != 1) {
      continue;
    }
    g.total_bytes -= it->second->memory_size;
    g.entries.erase(it);
  }
}

std::shared_ptr<CachedRegex> compile_pattern(const char* pattern) {
  regex_t* regex = nullptr;
  OnigErrorInfo einfo;
  const int result = onig_new(
    &regex,
    reinterpret_cast<const OnigUChar*>(pattern),
    reinterpret_cast<const OnigUChar*>(pattern + strlen(pattern)),
    ONIG_OPTION_CAPTURE_GROUP,
    ONIG_ENCODING_UTF8,
    ONIG_SYNTAX_DEFAULT,
    &einfo
  );

  if (result != ONIG_NORMAL || !regex) {
    return nullptr;
  }

  const bool has_g_anchor = strstr(pattern, "\\G") != nullptr;
  return std::make_shared<CachedRegex>(regex, estimate_pattern_memory(pattern, regex), has_g_anchor);
}

std::shared_ptr<CachedRegex> get_or_compile(const char* pattern) {
  auto& g = cache();
  std::lock_guard<std::mutex> lock(g.mutex);

  auto it = g.entries.find(pattern);
  if (it != g.entries.end()) {
    return it->second;
  }

  trim_unlocked(g, false);

  auto compiled = compile_pattern(pattern);
  if (!compiled) {
    return nullptr;
  }

  g.total_bytes += compiled->memory_size;
  g.entries.emplace(pattern, compiled);
  trim_unlocked(g, false);
  return compiled;
}

OnigRegSet* create_regset(const std::vector<std::shared_ptr<CachedRegex>>& patterns) {
  std::vector<regex_t*> regexes;
  regexes.reserve(patterns.size());
  for (const auto& pattern : patterns) {
    regexes.push_back(pattern->regex);
  }

  OnigRegSet* regset = nullptr;
  if (onig_regset_new(&regset, static_cast<int>(regexes.size()), regexes.data()) != ONIG_NORMAL) {
    return nullptr;
  }
  return regset;
}

void free_regset(OnigRegSet* regset) {
  if (!regset) {
    return;
  }
  for (int i = onig_regset_number_of_regex(regset) - 1; i >= 0; i--) {
    onig_regset_replace(regset, i, nullptr);
  }
  onig_regset_free(regset);
}

void free_context(OnigContext* context) {
  free_regset(context->regset);
  for (auto& search : context->searches) {
    if (search.region) {
      onig_region_free(search.region, 1);
    }
  }
  delete context;
}

struct ContextDeleter {
  void operator()(OnigContext* context) const {
    free_context(context);
  }
};

struct SearchMatch {
  int index = -1;
  const OnigRegion* region = nullptr;
};

int search_regset(OnigContext* context, const char* text, int text_length, int start_pos, SearchMatch& match) {
  const auto* str = reinterpret_cast<const OnigUChar*>(text);
  const auto* end = str + text_length;
  int match_pos = 0;
  const int r = onig_regset_search(
    context->regset,
    str,
    end,
    str + start_pos,
    end,
    ONIG_REGSET_POSITION_LEAD,
    ONIG_OPTION_NONE,
    &match_pos
  );
  if (r >= 0) {
    match.index = r;
    match.region = onig_regset_get_region(context->regset, r);
  }
  return r;
}

int search_pattern(
  const CachedRegex& pattern,
  PatternSearch& search,
  const char* text,
  int text_length,
  uint64_t string_id,
  int start_pos
) {
  const bool same_text = string_id != 0 && search.string_id == string_id;
  const bool still_valid = search.match_pos == ONIG_MISMATCH || search.match_pos >= start_pos;
  if (same_text && search.start_pos <= start_pos && still_valid) {
    return search.match_pos;
  }

  if (!search.region) {
    search.region = onig_region_new();
    if (!search.region) {
      throw std::bad_alloc();
    }
  }

  const auto* str = reinterpret_cast<const OnigUChar*>(text);
  const auto* end = str + text_length;
  const int r = onig_search(pattern.regex, str, end, str + start_pos, end, search.region, ONIG_OPTION_NONE);

  const bool cacheable = !pattern.has_g_anchor && r >= ONIG_MISMATCH;
  search.string_id = cacheable ? string_id : 0;
  search.start_pos = start_pos;
  search.match_pos = r;
  return r;
}

void search_patterns(
  OnigContext* context,
  const char* text,
  int text_length,
  uint64_t string_id,
  int start_pos,
  SearchMatch& match
) {
  int best_pos = -1;
  for (size_t i = 0; i < context->patterns.size(); i++) {
    PatternSearch& search = context->searches[i];
    const int pos = search_pattern(*context->patterns[i], search, text, text_length, string_id, start_pos);
    if (pos < 0 || (match.index >= 0 && pos >= best_pos)) {
      continue;
    }
    match.index = static_cast<int>(i);
    match.region = search.region;
    best_pos = pos;
    if (pos == start_pos) {
      break;
    }
  }
}

}  // namespace

void configure_pattern_cache(size_t max_entries, size_t max_bytes) {
  auto& g = cache();
  std::lock_guard<std::mutex> lock(g.mutex);
  if (max_entries > 0) {
    g.max_entries = max_entries;
  }
  if (max_bytes > 0) {
    g.max_bytes = max_bytes;
  }
  trim_unlocked(g, false);
}

void clear_unused_pattern_cache(void) {
  auto& g = cache();
  std::lock_guard<std::mutex> lock(g.mutex);
  trim_unlocked(g, true);
}

void trim_pattern_cache(void) {
  auto& g = cache();
  std::lock_guard<std::mutex> lock(g.mutex);
  trim_unlocked(g, false);
}

OnigCacheStats get_pattern_cache_stats(void) {
  auto& g = cache();
  std::lock_guard<std::mutex> lock(g.mutex);
  OnigCacheStats stats{};
  stats.entry_count = g.entries.size();
  stats.estimated_bytes = g.total_bytes;
  stats.scanner_count = g.scanner_count;
  stats.max_entries = g.max_entries;
  stats.max_bytes = g.effective_max_bytes();
  return stats;
}

OnigContext* create_scanner(const char** patterns, int pattern_count, size_t /*max_cache_size*/) {
  // TextMate rules can compile to an empty pattern list; patterns may then be null (std::vector::data()).
  if (pattern_count < 0 || (pattern_count > 0 && !patterns)) {
    return nullptr;
  }

  ensure_onig_initialized();

  try {
    std::unique_ptr<OnigContext, ContextDeleter> context(new OnigContext());
    const auto capacity = static_cast<size_t>(pattern_count);
    context->patterns.reserve(capacity);
    context->pattern_indices.reserve(capacity);

    std::unordered_set<const CachedRegex*> seen;
    seen.reserve(capacity);

    for (int i = 0; i < pattern_count; i++) {
      auto cached = get_or_compile(patterns[i]);
      if (!cached) {
        return nullptr;
      }
      if (!seen.insert(cached.get()).second) {
        continue;
      }
      context->patterns.push_back(std::move(cached));
      context->pattern_indices.push_back(i);
    }

    context->searches.resize(context->patterns.size());
    if (!context->patterns.empty()) {
      context->regset = create_regset(context->patterns);
    }

    {
      auto& g = cache();
      std::lock_guard<std::mutex> lock(g.mutex);
      g.scanner_count += 1;
    }

    return context.release();
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

OnigResult*
find_next_match(OnigContext* context, const char* text, int text_length, uint64_t string_id, int start_pos) {
  if (!context || !text || start_pos < 0 || start_pos > text_length || context->patterns.empty()) {
    return nullptr;
  }

  try {
    SearchMatch match;
    int r = ONIGERR_INVALID_ARGUMENT;
    if (context->regset && text_length < kRegSetMaxTextLength) {
      r = search_regset(context, text, text_length, start_pos, match);
    }
    if (r < ONIG_MISMATCH) {
      search_patterns(context, text, text_length, string_id, start_pos, match);
    }

    if (match.index < 0 || match.region->num_regs <= 0) {
      return nullptr;
    }

    const int capture_count = match.region->num_regs;
    context->last_captures.resize(static_cast<size_t>(capture_count) * 2);
    for (int i = 0; i < capture_count; i++) {
      context->last_captures[static_cast<size_t>(i) * 2] = match.region->beg[i];
      context->last_captures[static_cast<size_t>(i) * 2 + 1] = match.region->end[i];
    }

    context->last_result.pattern_index = context->pattern_indices[static_cast<size_t>(match.index)];
    context->last_result.match_start = context->last_captures[0];
    context->last_result.match_end = context->last_captures[1];
    context->last_result.capture_count = capture_count;
    context->last_result.capture_indices = context->last_captures.data();
    return &context->last_result;
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

void free_result(OnigResult* result) {
  (void)result;
}

void free_scanner(OnigContext* context) {
  if (!context) {
    return;
  }

  {
    auto& g = cache();
    std::lock_guard<std::mutex> lock(g.mutex);
    if (g.scanner_count > 0) {
      g.scanner_count -= 1;
    }
  }

  free_context(context);
}
