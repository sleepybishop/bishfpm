/* Exercise cooldown allocation and expiry without depending on candidate churn.
 */
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static size_t rebuild_allocations;
static int fail_rebuild;
static void *tracked_calloc(size_t n, size_t size, const char *function) {
  if (!strcmp(function, "cooldown_maintain")) {
    rebuild_allocations++;
    if (fail_rebuild)
      return NULL;
  }
  return calloc(n, size);
}
#define calloc(n, size) tracked_calloc((n), (size), __func__)
#include "../../lib/bishfpm.c"
#undef calloc

static bishfpm_group_t group(size_t capacity) {
  bishfpm_group_t g = {0};
  static const store_config_t text_config = {.ops = &store_text_ops};
  g.store.config = &text_config;
  g.cooldown_cap = capacity;
  g.cooldowns =
      calloc(capacity, sizeof(bishfpm_cooldown_entry_t) + 2 * sizeof(uint32_t));
  assert(g.cooldowns);
  return g;
}
static int update_hashed(bishfpm_group_t *g, unsigned id, uint64_t hash,
                         uint64_t now, bool *saturated) {
  char pattern[32];
  snprintf(pattern, sizeof(pattern), "pattern%u", id);
  *saturated = false;
  return check_and_update_cooldown(g, hash, pattern, 1, now, 100, saturated);
}
static int update(bishfpm_group_t *g, unsigned id, uint64_t now,
                  bool *saturated) {
  return update_hashed(g, id, id, now, saturated);
}
static void release(bishfpm_group_t *g) {
  free(g->cooldowns);
  free(g->cooldown_str);
}
static void reuse_and_saturation(void) {
  size_t limit = COOLDOWN_GROWTH_LIMIT;
  bishfpm_group_t g = group(limit);
  bool saturated;
  rebuild_allocations = 0;
  for (unsigned i = 0; i < limit; i++)
    assert(!update(&g, i, 1000, &saturated) && !saturated);
  assert(rebuild_allocations == 0);
  for (unsigned i = 0; i < 100; i++)
    assert(update(&g, 5000 + i, 1099, &saturated) && saturated);
  assert(update(&g, 0, 999, &saturated) && !saturated);
  assert(rebuild_allocations == 0);
  assert(!update(&g, 5000, 1100, &saturated) && !saturated);
  assert(g.cooldown_count == 1 && rebuild_allocations == 0);
  for (unsigned i = 0; i < limit - 1; i++)
    assert(!update(&g, i, 1100, &saturated) && !saturated);
  assert(!update(&g, 6000, 1200, &saturated) && !saturated);
  assert(g.cooldown_count == 1 && rebuild_allocations == 0);
  assert(update(&g, 6000, 1100, &saturated) && !saturated);
  release(&g);
}
static void stale_expiry_hint(void) {
  size_t limit = COOLDOWN_GROWTH_LIMIT;
  unsigned fill = (unsigned)(limit * 3 / 4);
  bishfpm_group_t g = group(limit);
  bool saturated;
  rebuild_allocations = 0;
  for (unsigned i = 0; i < fill; i++)
    assert(!update(&g, i, 0, &saturated));
  for (unsigned i = 0; i < fill; i++)
    assert(!update(&g, i, 100, &saturated));
  assert(!update(&g, fill + 10, 100, &saturated));
  assert(!update(&g, fill + 11, 100, &saturated));
  assert(g.cooldown_count == fill + 2 && rebuild_allocations == 0);
  assert(g.cooldown_oldest_ms == 100);
  release(&g);
}
static void allocation_failure(void) {
  size_t limit = COOLDOWN_GROWTH_LIMIT;
  bishfpm_group_t g = group(limit);
  bool saturated;
  for (unsigned i = 0; i < limit; i++)
    assert(!update(&g, i, 1000, &saturated));
  void *active = g.cooldowns;
  fail_rebuild = 1;
  assert(!update(&g, 5000, 1100, &saturated) && !saturated);
  assert(g.cooldowns == active && g.cooldown_count == 1);
  assert(update(&g, 5000, 1100, &saturated) && !saturated);
  fail_rebuild = 0;
  assert(!update(&g, 5001, 1100, &saturated) && !saturated);
  assert(g.cooldown_count == 2);
  release(&g);

  g = group(16);
  for (unsigned i = 0; i < 12; i++)
    assert(!update(&g, i, UINT64_MAX - 1, &saturated));
  fail_rebuild = 1;
  assert(!update(&g, 12, UINT64_MAX, &saturated) && !saturated);
  assert(g.cooldown_cap == 16 && g.cooldown_count == 13);
  assert(update(&g, 0, 0, &saturated) && !saturated);
  fail_rebuild = 0;
  assert(!update(&g, 13, UINT64_MAX, &saturated) && !saturated);
  assert(g.cooldown_cap == 32 && g.cooldown_count == 14);
  release(&g);
}
static void fallback_hint_and_probe_chains(void) {
  size_t limit = COOLDOWN_GROWTH_LIMIT;
  bishfpm_group_t g = group(limit);
  bool saturated;
  uint64_t hash = 2 * g.cooldown_cap - 2;
  for (unsigned i = 0; i < limit; i++)
    assert(!update_hashed(&g, i, hash, i ? 1050 : 1000, &saturated));
  fail_rebuild = 1;
  assert(!update_hashed(&g, 5000, hash, 1100, &saturated));
  assert(g.cooldown_oldest_ms == 1050);
  size_t allocations = rebuild_allocations;
  assert(update_hashed(&g, 5001, hash, 1100, &saturated) && saturated);
  assert(rebuild_allocations == allocations);
  for (unsigned i = 1; i < limit; i++)
    assert(update_hashed(&g, i, hash, 1100, &saturated) && !saturated);
  assert(update_hashed(&g, 5000, hash, 1100, &saturated) && !saturated);
  fail_rebuild = 0;
  release(&g);
}

static void prune_cooldowns(void) {
  bishfpm_config_t cfg;
  bishfpm_config_default(&cfg);
  cfg.item_rate_threshold = cfg.promotion_fraction = cfg.min_pattern_rate = 0;
  cfg.surge_mode = BISHFPM_SURGE_NONE;
  cfg.trigger_cooldown_ms = 100;
  cfg.ewma_half_life_ms = 1000;
  bishfpm_t *e = bishfpm_create(&cfg);
  assert(e);
  const char *ab[] = {"a", "b"};
  assert(bishfpm_add_event(e, "g", 1000, ab, 2, NULL, NULL) == 1);
  assert(!resize_groups(e, 0));
  assert(!resize_groups(e, SIZE_MAX / sizeof(bishfpm_group_t) + 1));
  /* force pruning to shrink the table and relocate the surviving group */
  assert(resize_groups(e, e->group_cap * 2));
  bishfpm_group_t *g = find_group(e, "g", NULL);
  assert(g && g->cooldown_count == 1);
  assert(bishfpm_prune(e, 1050, .01) == 0);
  g = find_group(e, "g", NULL);
  assert(g && g->cooldown_count == 1);
  assert(bishfpm_add_event(e, "g", 1050, ab, 2, NULL, NULL) == 0);
  assert(bishfpm_prune(e, 1100, .01) == 0);
  g = find_group(e, "g", NULL);
  assert(g && g->cooldown_count == 0);
  assert(bishfpm_add_event(e, "g", 1100, ab, 2, NULL, NULL) == 1);
  bishfpm_free(e);
}

static void identity_collisions(void) {
  bishfpm_group_t g = group(16);
  bool saturated;
  assert(!update_hashed(&g, 1, 0, 1000, &saturated) && !saturated);
  assert(!update_hashed(&g, 2, 0, 1000, &saturated) && !saturated);
  assert(update_hashed(&g, 1, 0, 1050, &saturated) && !saturated);
  assert(update_hashed(&g, 2, 0, 1050, &saturated) && !saturated);
  assert(g.cooldown_count == 2);
  release(&g);
}
/* cooldown growth stays within the configured memory bound and accounts for
 * both slot tables and string pool bytes */
static void memory_accounting(void) {
  bishfpm_config_t cfg;
  bishfpm_config_default(&cfg);
  cfg.min_itemset_order = cfg.max_itemset_order = 2;
  cfg.item_rate_threshold = cfg.item_share_threshold = 0;
  cfg.surge_mode = BISHFPM_SURGE_NONE;
  cfg.min_pattern_rate = 1;
  cfg.promotion_fraction = 0;
  cfg.trigger_cooldown_ms = 100;
  cfg.max_groups = 16;
  cfg.max_event_items = 16;
  cfg.topk_k = 16;
  cfg.max_memory_bytes = 128U << 20;
  bishfpm_t *e = bishfpm_create(&cfg);
  assert(e);
  const char *seed[] = {"a00", "b00"};
  assert(bishfpm_add_event(e, "g", 1000, seed, 2, NULL, NULL) == 1);
  bishfpm_group_t *g = find_group(e, "g", NULL);
  size_t slots_before = g->cooldown_cap;
  bishfpm_stats_t before, after;
  bishfpm_get_stats(e, &before);
  for (unsigned i = 1; i < 40; i++) {
    char a[16], b[16];
    snprintf(a, sizeof(a), "a%02u", i);
    snprintf(b, sizeof(b), "b%02u", i);
    const char *pair[] = {a, b};
    assert(bishfpm_add_event(e, "g", 1000, pair, 2, NULL, NULL) == 1);
  }
  bishfpm_get_stats(e, &after);
  assert(g->cooldown_cap > slots_before);
  assert(after.memory_current_bytes > before.memory_current_bytes);
  assert(after.memory_current_bytes <= after.memory_bound_bytes &&
         after.memory_bound_bytes <= cfg.max_memory_bytes);
  bishfpm_free(e);
}
static void subsumption_probe_equivalence(void) {
  const char *patterns[] = {"a\037b", "a\037c", "b\037c", "d\037e", "a\037bb"};
  const char *candidates[][3] = {
      {"a", "b", "c"}, {"a", "bb", "c"}, {"a", "d", "e"}, {"x", "y", "z"}};
  for (unsigned seeded = 0; seeded < 2; seeded++) {
    uint64_t seed = seeded ? UINT64_C(0xfedcba9876543210) : 0;
    bishfpm_config_t cfg;
    bishfpm_config_default(&cfg);
    cfg.hash_seed = seed;
    cfg.trigger_cooldown_ms = 100;
    cfg.subsumption_ratio = .85;
    cfg.ewma_half_life_ms = 1000;
    bishfpm_group_t g = group(16);
    g.store.state.text = bishfpm_topk_new(16, 1000);
    assert(g.store.state.text);
    bishfpm_topk_set_seed(g.store.state.text, seed);
    bool saturated = false;
    for (size_t i = 0; i < sizeof(patterns) / sizeof(*patterns); i++) {
      assert(bishfpm_topk_add(g.store.state.text, patterns[i], 10 + i, 1000) >
             0);
      assert(!check_and_update_cooldown(&g, bishfpm_hash_str(patterns[i], seed),
                                        patterns[i], 2, 1000 + i * 10, 100,
                                        &saturated));
    }
    for (unsigned pruned = 0; pruned < 2; pruned++) {
      if (pruned)
        assert(bishfpm_topk_prune(g.store.state.text, 1000, 12) == 2);
      for (uint64_t now = 990; now <= 1140; now += 10) {
        for (size_t candidate = 0; candidate < 4; candidate++) {
          for (unsigned rate = 0; rate < 20; rate++) {
            cfg.min_itemset_order = 1;
            bool scan = is_candidate_subsumed(
                &g, &cfg, NULL, 0, candidates[candidate], 3, rate, now);
            cfg.min_itemset_order = 2;
            bool probes = is_candidate_subsumed(
                &g, &cfg, NULL, 0, candidates[candidate], 3, rate, now);
            assert(scan == probes);
          }
        }
      }
    }
    bishfpm_topk_free(g.store.state.text);
    release(&g);
  }
}

static void full_stale_expiry_hint(void) {
  size_t limit = COOLDOWN_GROWTH_LIMIT;
  bishfpm_group_t g = group(limit);
  bool saturated;
  for (unsigned i = 0; i < limit; i++)
    assert(!update(&g, i, 1000, &saturated));
  for (unsigned i = 0; i < limit; i++)
    assert(!update(&g, i, 1100, &saturated));
  assert(g.cooldown_oldest_ms == 1000);
  size_t allocations = rebuild_allocations;
  assert(update(&g, 5000, 1100, &saturated) && saturated);
  assert(g.cooldown_oldest_ms == 1100);
  assert(g.cooldown_count == limit);
  assert(rebuild_allocations == allocations);
  assert(update(&g, 0, 1100, &saturated) && !saturated);
  release(&g);
}

int main(void) {
  subsumption_probe_equivalence();
  memory_accounting();
  prune_cooldowns();
  reuse_and_saturation();
  stale_expiry_hint();
  full_stale_expiry_hint();
  allocation_failure();
  identity_collisions();
  fallback_hint_and_probe_chains();
  puts("test_cooldown passed.");
}
