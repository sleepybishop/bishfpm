#include "bishfpm.h"
#include "facet.h"
#include "internal.h"
#include "intersect.h"
#include "store_plugin.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INITIAL_GROUP_CAPACITY 64
#define COOLDOWN_GROWTH_LIMIT 2048
#define COOLDOWN_STR_INIT 4096U

static size_t cooldown_str_limit(size_t cooldown_cap) {
  size_t cap = cooldown_cap > COOLDOWN_GROWTH_LIMIT ? cooldown_cap
                                                    : COOLDOWN_GROWTH_LIMIT;
  size_t limit = cap * 128U;
  if (limit < 65536U)
    limit = 65536U;
  return next_pow2(limit);
}

/* sorted unique metadata is compacted with the elevated key workspace */
typedef struct {
  const char *key;
  size_t length;
  uint64_t hash;
  double marginal;
  bool elevated;
} prepared_item_t;

typedef struct {
  prepared_item_t *items;
  const char **keys; /* unique keys during reservation, sorted elevated keys
                        after commit */
  size_t *lengths;
  uint64_t *hashes;
  facet_undo_t *facet_undo;
  wide_candidate_t *candidates;
  size_t candidate_cap;
  void *topk_scratch;
  size_t topk_scratch_bytes;
  bishfpm_trigger_t *trigger_buf;
  size_t count;
} prepared_event_t;

static size_t workspace_bytes(const bishfpm_config_t *c, bool has_extension) {
  size_t cand_cap = 1U + (size_t)c->max_intersections_per_event;
  size_t scratch =
      has_extension ? 0 : topk_reserve_scratch_bytes(c->topk_k, cand_cap);
  return c->max_event_items *
             (sizeof(prepared_item_t) + sizeof(const char *) + sizeof(size_t) +
              sizeof(uint64_t) + sizeof(facet_undo_t)) +
         sizeof(bishfpm_trigger_t) + cand_cap * sizeof(wide_candidate_t) +
         scratch;
}

typedef struct {
  uint64_t hash;
  uint64_t last_trigger_ms;
  uint32_t item_count;
  uint32_t str_off;
  uint16_t str_len;
} bishfpm_cooldown_entry_t;

/* internal group representation */
typedef struct {
  char *group_key;
  bishfpm_memory_budget_t *budget;
  uint64_t hash;
  bishfpm_rate_t group_rate;
  bishfpm_rate_t group_slow_rate;
  uint64_t first_time_ms;
  bool first_time_set;
  facet_table_t *facets;
  intersect_index_t *intersect;
  store_t store;
  bishfpm_cooldown_entry_t *cooldowns;
  size_t cooldown_cap, cooldown_count;
  char *cooldown_str;
  size_t cooldown_str_cap, cooldown_str_used;
  /* lower bound on the oldest trigger; refreshed during maintenance */
  uint64_t cooldown_oldest_ms;
  uint64_t max_time_ms;
  bishfpm_pattern_pressure_t pressure;
} bishfpm_group_t;

static bool cooldown_matches(const bishfpm_group_t *grp,
                             const bishfpm_cooldown_entry_t *entry,
                             const char *pattern) {
  return grp->cooldown_str &&
         strcmp(grp->cooldown_str + entry->str_off, pattern) == 0;
}

typedef enum {
  REJECT_INVALID,
  REJECT_REENTRANT,
  REJECT_EVENT_ITEMS,
  REJECT_PATTERN_LENGTH,
  REJECT_CANDIDATES,
  REJECT_GROUPS,
  REJECT_ALLOCATION,
  REJECT_REASON_COUNT
} rejection_reason_t;

/* engine instance */
struct bishfpm {
  bishfpm_config_t cfg;
  bishfpm_options_t options;
  bishfpm_memory_budget_t memory;
  store_config_t store_config;
  bishfpm_group_t *groups;
  size_t group_cap;
  size_t group_count;
  prepared_event_t workspace;
  bishfpm_stats_t stats;
  bishfpm_pattern_pressure_t pressure; /* counters from removed groups only */
  uint64_t rejected[REJECT_REASON_COUNT];
  bool busy;
};

static void pressure_add(bishfpm_pattern_pressure_t *to,
                         const bishfpm_pattern_pressure_t *from) {
  to->candidates_evaluated += from->candidates_evaluated;
  to->resident_updates += from->resident_updates;
  to->admissions += from->admissions;
  to->replacements += from->replacements;
  to->filtered_updates += from->filtered_updates;
  to->rejected_updates += from->rejected_updates;
  to->zero_weight_queries += from->zero_weight_queries;
}

static bishfpm_memory_budget_t *engine_budget(bishfpm_t *e) {
  return e->options.memory_mode == BISHFPM_MEMORY_DYNAMIC ? &e->memory : NULL;
}

void bishfpm_options_default(bishfpm_options_t *o) {
  if (o)
    *o = (bishfpm_options_t){BISHFPM_STORE_SS, 0, BISHFPM_MEMORY_CONSERVATIVE};
}

/* default config initialization */
void bishfpm_config_default(bishfpm_config_t *cfg) {
  if (!cfg) {
    return;
  }
  cfg->ewma_half_life_ms = BISHFPM_DEFAULT_HALF_LIFE_MS;
  cfg->baseline_half_life_ms = BISHFPM_DEFAULT_BASELINE_HALF_LIFE_MS;
  cfg->item_rate_threshold = BISHFPM_DEFAULT_ITEM_THRESHOLD;
  cfg->item_share_threshold = BISHFPM_DEFAULT_ITEM_SHARE_THRESHOLD;
  cfg->item_surge_ratio = BISHFPM_DEFAULT_ITEM_SURGE_RATIO;
  cfg->surge_mode = BISHFPM_SURGE_BURST;
  cfg->promotion_fraction = BISHFPM_DEFAULT_PROMOTION_FRAC;
  cfg->min_pattern_rate = BISHFPM_DEFAULT_MIN_PATTERN_RATE;
  cfg->min_lift = BISHFPM_DEFAULT_MIN_LIFT;
  cfg->subsumption_ratio = BISHFPM_DEFAULT_SUBSUMPTION_RATIO;
  cfg->closure_ratio = BISHFPM_DEFAULT_CLOSURE_RATIO;
  cfg->min_itemset_order = BISHFPM_DEFAULT_MIN_ORDER;
  cfg->max_itemset_order = BISHFPM_DEFAULT_MAX_ORDER;
  cfg->topk_k = BISHFPM_DEFAULT_TOPK_K;
  cfg->trigger_cooldown_ms = BISHFPM_DEFAULT_COOLDOWN_MS;
  cfg->max_groups = BISHFPM_DEFAULT_MAX_GROUPS;
  cfg->facet_delimiter = BISHFPM_DEFAULT_FACET_DELIMITER;
  cfg->max_facets_per_group = BISHFPM_DEFAULT_MAX_FACETS_PER_GROUP;
  cfg->facet_capacity = BISHFPM_DEFAULT_FACET_CAPACITY;
  cfg->intersection_capacity = BISHFPM_DEFAULT_INTERSECTION_CAPACITY;
  cfg->max_intersections_per_event = BISHFPM_DEFAULT_MAX_INTERSECTIONS;
  cfg->hash_seed = BISHFPM_DEFAULT_HASH_SEED;
  cfg->max_event_items = 256;
  cfg->max_memory_bytes = 256U * 1024U * 1024U;
}

static bool surge_enabled(const bishfpm_config_t *c) {
  if (c->surge_mode == BISHFPM_SURGE_NONE)
    return false;
  if (c->surge_mode == BISHFPM_SURGE_BURST)
    return true;
  return c->item_surge_ratio > 0.0;
}

static double effective_slow_half(const bishfpm_config_t *c) {
  if (!surge_enabled(c))
    return 0.0;
  return c->baseline_half_life_ms > 0.0 ? c->baseline_half_life_ms
                                        : c->ewma_half_life_ms * 10.0;
}

/* validate configuration parameters */
static bool validate_config(const bishfpm_config_t *c) {
  if (!c) {
    return false;
  }
  if (!isfinite(c->ewma_half_life_ms) || c->ewma_half_life_ms <= 0.0) {
    return false;
  }
  if (!isfinite(c->baseline_half_life_ms) || c->baseline_half_life_ms < 0.0) {
    return false;
  }
  if (c->baseline_half_life_ms > 0.0 &&
      c->baseline_half_life_ms <= c->ewma_half_life_ms) {
    return false;
  }
  if (!isfinite(c->item_rate_threshold) || c->item_rate_threshold < 0.0) {
    return false;
  }
  if (!isfinite(c->item_share_threshold) || c->item_share_threshold < 0.0 ||
      c->item_share_threshold > 1.0) {
    return false;
  }
  if (!isfinite(c->item_surge_ratio) || c->item_surge_ratio < 0.0) {
    return false;
  }
  if (c->surge_mode != BISHFPM_SURGE_BURST &&
      c->surge_mode != BISHFPM_SURGE_SHARE &&
      c->surge_mode != BISHFPM_SURGE_VELOCITY &&
      c->surge_mode != BISHFPM_SURGE_NONE) {
    return false;
  }
  if (surge_enabled(c) && c->baseline_half_life_ms == 0.0 &&
      !isfinite(c->ewma_half_life_ms * 10.0)) {
    return false;
  }
  if (!isfinite(c->promotion_fraction) || c->promotion_fraction < 0.0 ||
      c->promotion_fraction > 1.0) {
    return false;
  }
  if (!isfinite(c->min_pattern_rate) || c->min_pattern_rate < 0.0) {
    return false;
  }
  if (c->surge_mode == BISHFPM_SURGE_BURST && c->promotion_fraction == 0.0 &&
      c->min_pattern_rate == 0.0) {
    return false;
  }
  /* admission loss guard: item threshold must not exceed pattern threshold */
  if (c->min_pattern_rate > 0.0 &&
      c->item_rate_threshold > c->min_pattern_rate) {
    return false;
  }
  if (!isfinite(c->min_lift) || c->min_lift < 0.0) {
    return false;
  }
  if (!isfinite(c->subsumption_ratio) || c->subsumption_ratio < 0.0 ||
      c->subsumption_ratio > 1.0) {
    return false;
  }
  if (!isfinite(c->closure_ratio) || c->closure_ratio < 0.0 ||
      c->closure_ratio > 1.0) {
    return false;
  }
  if (c->subsumption_ratio > 0.0 && c->closure_ratio > 0.0 &&
      c->subsumption_ratio > c->closure_ratio) {
    return false;
  }
  if (c->min_itemset_order < 1 ||
      c->min_itemset_order > BISHFPM_MAX_ITEMSET_ORDER) {
    return false;
  }
  if (c->max_itemset_order < c->min_itemset_order ||
      c->max_itemset_order > BISHFPM_MAX_ITEMSET_ORDER) {
    return false;
  }
  if (c->topk_k == 0 || c->topk_k > 1000000) {
    return false;
  }
  if (!c->max_facets_per_group || c->max_facets_per_group > 256 ||
      !c->facet_capacity || c->facet_capacity > 4096 ||
      c->intersection_capacity > 512 || c->max_intersections_per_event > 256) {
    return false;
  }
  if (!c->max_groups || c->max_groups > 65536 || !c->max_event_items ||
      c->max_event_items > BISHFPM_MAX_EVENT_ITEMS || !c->max_memory_bytes)
    return false;
  return true;
}

/* upper bound on library-requested payload, including concurrent old/new
 * tables during reservation, pruning, and cooldown growth */
static size_t memory_bound(const bishfpm_config_t *c,
                           const store_config_t *store) {
  size_t store_bytes = store->ops->bytes(store);
  if (store_bytes == SIZE_MAX)
    return SIZE_MAX;
  size_t slot_cap = next_pow2((size_t)c->topk_k * 2);
  size_t group_cap = next_pow2((size_t)c->max_groups * 2);
  if (group_cap < INITIAL_GROUP_CAPACITY)
    group_cap = INITIAL_GROUP_CAPACITY;
  size_t cooldown_cap =
      slot_cap > COOLDOWN_GROWTH_LIMIT ? slot_cap : COOLDOWN_GROWTH_LIMIT;
  size_t str_limit = cooldown_str_limit(cooldown_cap);
  size_t facets_b =
      facet_table_max_bytes(c->max_facets_per_group, c->facet_capacity);
  size_t inter_b =
      c->intersection_capacity
          ? intersect_max_bytes(c->intersection_capacity, c->max_itemset_order)
          : 0;
  if (!str_limit || facets_b == SIZE_MAX || inter_b == SIZE_MAX)
    return SIZE_MAX;
  uint64_t per_group =
      BISHFPM_MAX_GROUP_KEY_LEN +
      2 * (uint64_t)cooldown_cap *
          (sizeof(bishfpm_cooldown_entry_t) + 2 * sizeof(uint32_t)) +
      (uint64_t)str_limit + (uint64_t)(str_limit / 2) + (uint64_t)facets_b +
      (uint64_t)inter_b;
  uint64_t total = sizeof(bishfpm_t) +
                   workspace_bytes(c, store->extension != NULL) +
                   2 * (uint64_t)group_cap * sizeof(bishfpm_group_t) +
                   per_group * c->max_groups;
  size_t result, stores;
  if (total > SIZE_MAX || !size_mul(store_bytes, c->max_groups, &stores) ||
      !size_add((size_t)total, stores, &result))
    return SIZE_MAX;
  if (store->extension) {
    store_extension_t *x = store->extension;
    if (!size_add(result, sizeof(*x), &result) ||
        !size_add(result, x->plan.engine_peak_bytes, &result))
      return SIZE_MAX;
  }
  return result;
}

/* create engine instance */
static bishfpm_t *create_internal(const bishfpm_config_t *cfg,
                                  const bishfpm_options_t *options,
                                  store_extension_t *extension) {
  bishfpm_options_t o;
  bishfpm_options_default(&o);
  if (options)
    o = *options;
  if ((o.store != BISHFPM_STORE_SS && o.store != BISHFPM_STORE_FSS) ||
      (o.memory_mode != BISHFPM_MEMORY_CONSERVATIVE &&
       o.memory_mode != BISHFPM_MEMORY_DYNAMIC) ||
      o.sketch_width > (1U << 24) ||
      (o.store == BISHFPM_STORE_FSS ? !o.sketch_width : o.sketch_width != 0))
    return NULL;
  bishfpm_config_t c;
  if (cfg) {
    c = *cfg;
  } else {
    bishfpm_config_default(&c);
  }

  if (!validate_config(&c)) {
    return NULL;
  }

  store_config_t selected = {0};
  selected.ops = extension ? store_extension_ops(extension) : &store_text_ops;
  selected.extension = extension;
  selected.mining = &c;
  selected.sketch_width = o.sketch_width;
  if (!selected.ops->validate(&selected))
    return NULL;
  size_t bound = o.memory_mode == BISHFPM_MEMORY_DYNAMIC
                     ? sizeof(bishfpm_t) +
                           INITIAL_GROUP_CAPACITY * sizeof(bishfpm_group_t) +
                           workspace_bytes(&c, extension != NULL)
                     : memory_bound(&c, &selected);
  if (bound == SIZE_MAX || bound > c.max_memory_bytes)
    return NULL;

  bishfpm_t *engine = calloc(1, sizeof(bishfpm_t));
  if (!engine) {
    return NULL;
  }

  engine->cfg = c;
  engine->options = o;
  engine->memory.limit = c.max_memory_bytes;
  engine->memory.current = engine->memory.peak = sizeof(*engine);
  engine->store_config = selected;
  engine->store_config.mining = &engine->cfg;
  bishfpm_memory_budget_t *budget = engine_budget(engine);
  engine->busy = false; /* construction has not published the engine */
  engine->stats.memory_bound_bytes =
      o.memory_mode == BISHFPM_MEMORY_DYNAMIC ? c.max_memory_bytes : bound;
  if (extension) {
    store_extension_t *owned = memory_calloc(budget, 1, sizeof(*owned));
    if (!owned) {
      memory_free(budget, engine, sizeof(*engine));
      return NULL;
    }
    *owned = *extension;
    engine->store_config.extension = owned;
    if (!store_extension_init(owned, budget, &engine->cfg, extension->config,
                              extension->bytes)) {
      /* failed clones clean their own allocations */
      memory_free(budget, owned, sizeof(*owned));
      engine->store_config.extension = NULL;
      memory_free(budget, engine, sizeof(*engine));
      return NULL;
    }
  }
  engine->group_cap = INITIAL_GROUP_CAPACITY;
  engine->groups =
      memory_calloc(budget, engine->group_cap, sizeof(bishfpm_group_t));
  if (!engine->groups) {
    bishfpm_free(engine);
    return NULL;
  }

  engine->workspace.items =
      memory_calloc(budget, c.max_event_items, sizeof(prepared_item_t));
  engine->workspace.keys =
      memory_calloc(budget, c.max_event_items, sizeof(const char *));
  engine->workspace.lengths =
      memory_calloc(budget, c.max_event_items, sizeof(size_t));
  engine->workspace.hashes =
      memory_calloc(budget, c.max_event_items, sizeof(uint64_t));
  engine->workspace.facet_undo =
      memory_calloc(budget, c.max_event_items, sizeof(facet_undo_t));
  engine->workspace.trigger_buf =
      memory_calloc(budget, 1, sizeof(bishfpm_trigger_t));
  engine->workspace.candidate_cap = 1U + (size_t)c.max_intersections_per_event;
  engine->workspace.candidates = memory_calloc(
      budget, engine->workspace.candidate_cap, sizeof(wide_candidate_t));
  engine->workspace.topk_scratch_bytes =
      extension ? 0
                : topk_reserve_scratch_bytes(c.topk_k,
                                             engine->workspace.candidate_cap);
  if (engine->workspace.topk_scratch_bytes)
    engine->workspace.topk_scratch =
        memory_malloc(budget, engine->workspace.topk_scratch_bytes);
  if (!engine->workspace.items || !engine->workspace.keys ||
      !engine->workspace.lengths || !engine->workspace.hashes ||
      !engine->workspace.facet_undo || !engine->workspace.trigger_buf ||
      !engine->workspace.candidates ||
      (engine->workspace.topk_scratch_bytes &&
       !engine->workspace.topk_scratch)) {
    bishfpm_free(engine);
    return NULL;
  }

  return engine;
}

bishfpm_t *
bishfpm_create_with_store(const bishfpm_config_t *cfg,
                          const bishfpm_store_engine_options_t *options,
                          const bishfpm_store_descriptor_t *descriptor,
                          const void *settings, size_t size) {
  bishfpm_config_t c;
  if (cfg)
    c = *cfg;
  else
    bishfpm_config_default(&c);
  bishfpm_store_engine_options_t defaults;
  bishfpm_store_engine_options_default(&defaults);
  const bishfpm_store_engine_options_t *o = options ? options : &defaults;
  if (o->abi_version != BISHFPM_STORE_ABI_V2 || o->struct_size < sizeof(*o))
    return NULL;
  c.topk_k = o->notification_capacity;
  if (!validate_config(&c))
    return NULL;
  store_extension_t extension;
  if (!store_extension_validate(descriptor, o, &c, settings, size, &extension))
    return NULL;
  /* raw settings live only through synchronous construction */
  extension.config = (void *)settings;
  extension.bytes = size;
  bishfpm_options_t engine_options = {BISHFPM_STORE_SS, 0,
                                      (bishfpm_memory_mode_t)o->memory_mode};
  return create_internal(&c, &engine_options, &extension);
}

bishfpm_t *bishfpm_create(const bishfpm_config_t *cfg) {
  return create_internal(cfg, NULL, NULL);
}

bishfpm_t *bishfpm_create_with_options(const bishfpm_config_t *c,
                                       const bishfpm_options_t *o) {
  return create_internal(c, o, NULL);
}

/* free single group resources */
static void free_group_resources(bishfpm_group_t *grp) {
  if (!grp || !grp->group_key) {
    return;
  }
  memory_free(grp->budget, grp->group_key, strlen(grp->group_key) + 1);
  if (grp->facets) {
    facet_table_free(grp->facets);
  }
  if (grp->intersect) {
    intersect_free(grp->intersect);
  }
  if (grp->store.config)
    grp->store.config->ops->destroy(&grp->store);
  if (grp->cooldowns) {
    memory_free(grp->budget, grp->cooldowns,
                grp->cooldown_cap *
                    (sizeof(bishfpm_cooldown_entry_t) + 2 * sizeof(uint32_t)));
  }
  if (grp->cooldown_str) {
    memory_free(grp->budget, grp->cooldown_str, grp->cooldown_str_cap);
  }
  memset(grp, 0, sizeof(bishfpm_group_t));
}

/* free engine instance */
void bishfpm_free(bishfpm_t *engine) {
  if (!engine || engine->busy) {
    return;
  }
  bishfpm_memory_budget_t *budget = engine_budget(engine);
  if (engine->groups) {
    for (size_t i = 0; i < engine->group_cap; i++) {
      if (engine->groups[i].group_key) {
        free_group_resources(&engine->groups[i]);
      }
    }
    memory_free(budget, engine->groups,
                engine->group_cap * sizeof(*engine->groups));
  }
  memory_free(budget, engine->workspace.items,
              engine->cfg.max_event_items * sizeof(prepared_item_t));
  memory_free(budget, engine->workspace.keys,
              engine->cfg.max_event_items * sizeof(const char *));
  memory_free(budget, engine->workspace.lengths,
              engine->cfg.max_event_items * sizeof(size_t));
  memory_free(budget, engine->workspace.hashes,
              engine->cfg.max_event_items * sizeof(uint64_t));
  memory_free(budget, engine->workspace.facet_undo,
              engine->cfg.max_event_items * sizeof(facet_undo_t));
  memory_free(budget, engine->workspace.trigger_buf, sizeof(bishfpm_trigger_t));
  memory_free(budget, engine->workspace.candidates,
              engine->workspace.candidate_cap * sizeof(wide_candidate_t));
  memory_free(budget, engine->workspace.topk_scratch,
              engine->workspace.topk_scratch_bytes);
  if (engine->store_config.extension) {
    store_extension_t *x = engine->store_config.extension;
    x->descriptor.destroy_config(&x->host, x->config);
    assert(x->bytes == 0);
    memory_free(budget, x, sizeof(*x));
  }
  memory_free(budget, engine, sizeof(*engine));
}

/* resize group hash table */
static bool resize_groups(bishfpm_t *engine, size_t new_cap) {
  if (!new_cap || new_cap > SIZE_MAX / sizeof(bishfpm_group_t))
    return false;
  bishfpm_group_t *new_groups =
      memory_calloc(engine_budget(engine), new_cap, sizeof(bishfpm_group_t));
  if (!new_groups) {
    return false;
  }

  size_t mask = new_cap - 1;
  for (size_t i = 0; i < engine->group_cap; i++) {
    if (!engine->groups[i].group_key) {
      continue;
    }
    size_t idx = (size_t)(engine->groups[i].hash & mask);
    while (new_groups[idx].group_key) {
      idx = (idx + 1) & mask;
    }
    new_groups[idx] = engine->groups[i];
  }

  memory_free(engine_budget(engine), engine->groups,
              engine->group_cap * sizeof(*engine->groups));
  engine->groups = new_groups;
  engine->group_cap = new_cap;
  return true;
}

/* Missing lookups stop at the first empty slot; identity includes full key. */
static bishfpm_group_t *find_group(const bishfpm_t *engine, const char *key,
                                   size_t *slot) {
  if (!engine || !key)
    return NULL;
  uint64_t hash = bishfpm_hash_str(key, engine->cfg.hash_seed);
  size_t idx = hash & (engine->group_cap - 1);
  while (engine->groups[idx].group_key) {
    if (engine->groups[idx].hash == hash &&
        strcmp(engine->groups[idx].group_key, key) == 0)
      return &engine->groups[idx];
    idx = (idx + 1) & (engine->group_cap - 1);
  }
  if (slot)
    *slot = idx;
  return NULL;
}

static bishfpm_group_t *get_or_create_group(bishfpm_t *engine,
                                            const char *group_key,
                                            rejection_reason_t *reason) {
  size_t idx;
  bishfpm_group_t *existing = find_group(engine, group_key, &idx);
  if (existing)
    return existing;
  uint64_t h = bishfpm_hash_str(group_key, engine->cfg.hash_seed);
  size_t mask;

  /* check max group budget */
  if (engine->cfg.max_groups > 0 &&
      engine->group_count >= engine->cfg.max_groups) {
    *reason = REJECT_GROUPS;
    return NULL;
  }

  if (engine->group_count * 10 >= engine->group_cap * 7) {
    if (!resize_groups(engine, engine->group_cap * 2))
      return NULL;
    mask = engine->group_cap - 1;
    idx = h & mask;
    while (engine->groups[idx].group_key)
      idx = (idx + 1) & mask;
  }

  /* initialize new group */
  bishfpm_group_t *grp = &engine->groups[idx];
  grp->budget = engine_budget(engine);
  grp->store.config = &engine->store_config;
  grp->group_key = memory_strdup(grp->budget, group_key);
  if (!grp->group_key) {
    return NULL;
  }
  grp->hash = h;
  bishfpm_rate_init(&grp->group_rate);
  bishfpm_rate_init(&grp->group_slow_rate);
  grp->first_time_ms = 0;
  grp->first_time_set = false;

  grp->facets = facet_table_new(
      engine->cfg.max_facets_per_group, engine->cfg.facet_capacity,
      engine->cfg.facet_delimiter, engine->cfg.hash_seed, grp->budget);
  if (!grp->facets) {
    free_group_resources(grp);
    return NULL;
  }
  if (engine->cfg.intersection_capacity) {
    grp->intersect = intersect_new(engine->cfg.intersection_capacity,
                                   engine->cfg.max_itemset_order,
                                   engine->cfg.hash_seed, grp->budget);
    if (!grp->intersect) {
      free_group_resources(grp);
      return NULL;
    }
  }

  if (!engine->store_config.ops->create(&grp->store, grp->budget)) {
    free_group_resources(grp);
    return NULL;
  }
  grp->cooldown_cap = next_pow2(engine->cfg.topk_k * 2);
  grp->cooldowns =
      memory_calloc(grp->budget, grp->cooldown_cap,
                    sizeof(bishfpm_cooldown_entry_t) + 2 * sizeof(uint32_t));
  if (!grp->cooldowns) {
    free_group_resources(grp);
    return NULL;
  }

  engine->group_count++;
  return grp;
}

_Static_assert(sizeof(bishfpm_cooldown_entry_t) % _Alignof(uint32_t) == 0,
               "cooldown entry size must be a multiple of uint32_t alignment");

/* identities are dense; a separate index keeps <=50% load even at saturation */
static uint32_t *cooldown_index(bishfpm_cooldown_entry_t *table,
                                size_t capacity) {
  return (uint32_t *)(table + capacity);
}

static void cooldown_index_insert(bishfpm_cooldown_entry_t *table,
                                  size_t capacity, size_t entry_index) {
  uint32_t *index = cooldown_index(table, capacity);
  size_t mask = 2 * capacity - 1;
  size_t slot = table[entry_index].hash & mask;
  while (index[slot])
    slot = (slot + 1) & mask;
  index[slot] = (uint32_t)entry_index + 1;
}

/* read-only identity lookup; callers decide whether to refresh timestamp */
static bishfpm_cooldown_entry_t *
find_cooldown(bishfpm_group_t *grp, uint64_t hash, const char *pattern) {
  size_t mask = 2 * grp->cooldown_cap - 1;
  uint32_t *index = cooldown_index(grp->cooldowns, grp->cooldown_cap);
  size_t slot = hash & mask;
  while (index[slot]) {
    bishfpm_cooldown_entry_t *entry = &grp->cooldowns[index[slot] - 1];
    if (entry->hash == hash && cooldown_matches(grp, entry, pattern))
      return entry;
    slot = (slot + 1) & mask;
  }
  return NULL;
}

/* compact text cooldown strings in place; offsets are strictly monotonic */
static void cooldown_str_compact(bishfpm_group_t *grp, size_t count) {
  if (!grp->cooldown_str) {
    grp->cooldown_str_used = 0;
    return;
  }
  size_t pos = 0;
  for (size_t i = 0; i < count; i++) {
    bishfpm_cooldown_entry_t *tc = &grp->cooldowns[i];
    size_t len = (size_t)tc->str_len + 1;
    if (tc->str_off != pos) {
      memmove(grp->cooldown_str + pos, grp->cooldown_str + tc->str_off, len);
      tc->str_off = (uint32_t)pos;
    }
    pos += len;
  }
  grp->cooldown_str_used = pos;
}

/* expire entries in place without allocating; only allocate on growth */
static size_t cooldown_maintain(bishfpm_group_t *grp, size_t capacity,
                                uint64_t now_ms, uint64_t cooldown_ms,
                                bool expire) {
  uint64_t oldest = UINT64_MAX;
  uint64_t ref_time = effective_time(now_ms, grp->max_time_ms);
  size_t count = 0;
  for (size_t i = 0; i < grp->cooldown_count; i++) {
    const bishfpm_cooldown_entry_t *entry = &grp->cooldowns[i];
    if (expire && ref_time >= entry->last_trigger_ms &&
        ref_time - entry->last_trigger_ms >= cooldown_ms)
      continue;
    if (entry->last_trigger_ms < oldest)
      oldest = entry->last_trigger_ms;
    if (count != i)
      grp->cooldowns[count] = *entry;
    count++;
  }
  if (count != grp->cooldown_count)
    cooldown_str_compact(grp, count);
  size_t bytes_per_entry =
      sizeof(bishfpm_cooldown_entry_t) + 2 * sizeof(uint32_t);
  bishfpm_cooldown_entry_t *table =
      capacity == grp->cooldown_cap
          ? NULL
          : memory_calloc(grp->budget, capacity, bytes_per_entry);
  if (!table) {
    if (count != grp->cooldown_count) {
      memset(cooldown_index(grp->cooldowns, grp->cooldown_cap), 0,
             2 * grp->cooldown_cap * sizeof(uint32_t));
      for (size_t i = 0; i < count; i++)
        cooldown_index_insert(grp->cooldowns, grp->cooldown_cap, i);
      grp->cooldown_count = count;
    }
    grp->cooldown_oldest_ms = oldest;
    return count;
  }
  if (count) {
    memcpy(table, grp->cooldowns, count * sizeof(bishfpm_cooldown_entry_t));
    for (size_t i = 0; i < count; i++)
      cooldown_index_insert(table, capacity, i);
  }
  memory_free(grp->budget, grp->cooldowns, grp->cooldown_cap * bytes_per_entry);
  grp->cooldowns = table;
  grp->cooldown_cap = capacity;
  grp->cooldown_count = count;
  grp->cooldown_oldest_ms = oldest;
  return count;
}

static bool cooldown_str_reserve(bishfpm_group_t *grp, size_t need,
                                 uint64_t ref_time, uint64_t cooldown_ms,
                                 bool can_expire) {
  if (grp->cooldown_str &&
      grp->cooldown_str_used + need <= grp->cooldown_str_cap)
    return true;
  if (can_expire) {
    cooldown_maintain(grp, grp->cooldown_cap, ref_time, cooldown_ms, true);
    if (grp->cooldown_str &&
        grp->cooldown_str_used + need <= grp->cooldown_str_cap)
      return true;
  }
  size_t limit = cooldown_str_limit(grp->cooldown_cap);
  if (!limit || grp->cooldown_str_used + need > limit)
    return false;
  size_t new_cap =
      grp->cooldown_str_cap ? grp->cooldown_str_cap : COOLDOWN_STR_INIT;
  while (new_cap < grp->cooldown_str_used + need && new_cap < limit)
    new_cap *= 2;
  if (new_cap > limit)
    new_cap = limit;
  if (new_cap < grp->cooldown_str_used + need)
    return false;
  char *next = memory_malloc(grp->budget, new_cap);
  if (!next)
    return false;
  if (grp->cooldown_str && grp->cooldown_str_used)
    memcpy(next, grp->cooldown_str, grp->cooldown_str_used);
  memory_free(grp->budget, grp->cooldown_str, grp->cooldown_str_cap);
  grp->cooldown_str = next;
  grp->cooldown_str_cap = new_cap;
  return true;
}

/* check cooldown and record notification identity independently of residency */
static bool check_and_update_cooldown(bishfpm_group_t *grp, uint64_t hash,
                                      const char *pattern, uint32_t item_count,
                                      uint64_t now_ms, uint64_t cooldown_ms,
                                      bool *saturated) {
  if (!grp->cooldowns || !grp->cooldown_cap || !cooldown_ms)
    return false;
  if (now_ms > grp->max_time_ms)
    grp->max_time_ms = now_ms;
  uint64_t ref_time = grp->max_time_ms;
  bishfpm_cooldown_entry_t *existing = find_cooldown(grp, hash, pattern);
  if (existing) {
    if (now_ms < existing->last_trigger_ms ||
        now_ms - existing->last_trigger_ms < cooldown_ms)
      return true;
    existing->last_trigger_ms = ref_time;
    existing->item_count = item_count;
    return false;
  }

  bool can_expire = grp->cooldown_count &&
                    ref_time >= grp->cooldown_oldest_ms &&
                    ref_time - grp->cooldown_oldest_ms >= cooldown_ms;
  if (grp->cooldown_count * 10 >= grp->cooldown_cap * 7) {
    if (can_expire)
      cooldown_maintain(grp, grp->cooldown_cap, ref_time, cooldown_ms, true);
    if (grp->cooldown_count * 10 >= grp->cooldown_cap * 7 &&
        grp->cooldown_cap < COOLDOWN_GROWTH_LIMIT)
      cooldown_maintain(grp, grp->cooldown_cap * 2, ref_time, cooldown_ms,
                        false);
  }

  if (grp->cooldown_count == grp->cooldown_cap) {
    *saturated = true;
    return true;
  }
  size_t pat_len = strnlen(pattern, BISHFPM_MAX_PATTERN_LEN);
  if (pat_len >= BISHFPM_MAX_PATTERN_LEN) {
    *saturated = true;
    return true;
  }
  bool expire_now = grp->cooldown_count &&
                    ref_time >= grp->cooldown_oldest_ms &&
                    ref_time - grp->cooldown_oldest_ms >= cooldown_ms;
  if (!cooldown_str_reserve(grp, pat_len + 1, ref_time, cooldown_ms,
                            expire_now)) {
    *saturated = true;
    return true;
  }
  size_t entry_index = grp->cooldown_count++;
  bishfpm_cooldown_entry_t *entry = &grp->cooldowns[entry_index];
  entry->hash = hash;
  entry->str_off = (uint32_t)grp->cooldown_str_used;
  entry->str_len = (uint16_t)pat_len;
  memcpy(grp->cooldown_str + grp->cooldown_str_used, pattern, pat_len);
  grp->cooldown_str[grp->cooldown_str_used + pat_len] = '\0';
  grp->cooldown_str_used += pat_len + 1;
  entry->last_trigger_ms = ref_time;
  entry->item_count = item_count;
  if (grp->cooldown_count == 1 || ref_time < grp->cooldown_oldest_ms)
    grp->cooldown_oldest_ms = ref_time;
  cooldown_index_insert(grp->cooldowns, grp->cooldown_cap, entry_index);
  return false;
}

/* check if all items in sub_pattern exist in sup_items */
static bool is_pattern_subset(const char *sub_pattern,
                              const char *const *sup_items, size_t sup_len) {
  if (!sub_pattern || !*sub_pattern)
    return false;
  size_t j = 0;
  const char *token = sub_pattern;
  while (*token) {
    const char *end = strchr(token, BISHFPM_ITEM_DELIM);
    size_t length = end ? (size_t)(end - token) : strlen(token);
    bool matched = false;
    while (j < sup_len) {
      int cmp = strncmp(sup_items[j], token, length);
      if (!cmp && sup_items[j][length])
        cmp = 1; /* token is a strict prefix of this item */
      j++;
      if (cmp > 0)
        return false;
      if (!cmp) {
        matched = true;
        break;
      }
    }
    if (!matched)
      return false;
    if (!end)
      return true;
    token = end + 1;
  }
  return false;
}

/* check if candidate is subsumed by an active subset trigger */
static inline double store_query_effective_lower(const bishfpm_group_t *g,
                                                 const wide_candidate_t *cands,
                                                 size_t cand_count,
                                                 const char *key, size_t len,
                                                 uint64_t hash, uint64_t now,
                                                 double half_life) {
  for (size_t i = 0; i < cand_count; i++) {
    if (cands[i].hash == hash && cands[i].pattern_len == len &&
        memcmp(cands[i].pattern, key, len) == 0) {
      return cands[i].update.present
                 ? cands[i].update.lower + cands[i].inherited_lower
                 : 0.0;
    }
  }
  store_result_t r = g->store.config->ops->query_text(&g->store, key, now);
  /* sketch estimates survive eviction; only resident subsets suppress */
  if (!r.count.present)
    return 0.0;
  return intersect_lookup_effective(g->intersect, key, len, hash, r.count.lower,
                                    now, half_life);
}
static bool
is_candidate_subsumed(bishfpm_group_t *grp, const wide_candidate_t *cands,
                      size_t cand_count, const char *const *subset_items,
                      size_t subset_len, double candidate_rate, uint64_t now_ms,
                      uint64_t cooldown_ms, double subsumption_ratio,
                      size_t min_order, uint64_t hash_seed, double half_life) {
  if (subsumption_ratio <= 0.0 || !cooldown_ms || !grp->cooldowns ||
      !grp->cooldown_count || subset_len <= min_order) {
    return false;
  }
  if ((subset_len == 3 || subset_len == 4) && min_order == 2 &&
      grp->cooldown_count > (subset_len == 3 ? 3u : 10u)) {
    size_t lengths[4];
    for (size_t i = 0; i < subset_len; i++)
      lengths[i] = strlen(subset_items[i]);
    char sub[BISHFPM_MAX_PATTERN_LEN];
    unsigned limit = (1u << subset_len) - 1;
    for (unsigned mask = 3; mask < limit; mask++) {
      if (!(mask & (mask - 1)))
        continue;
      size_t length = 0;
      for (size_t i = 0; i < subset_len; i++) {
        if (!(mask & (1u << i)))
          continue;
        if (length)
          sub[length++] = BISHFPM_ITEM_DELIM;
        memcpy(sub + length, subset_items[i], lengths[i]);
        length += lengths[i];
      }
      sub[length] = '\0';
      uint64_t hash = bishfpm_murmur3_64(sub, length, hash_seed);
      const bishfpm_cooldown_entry_t *entry = find_cooldown(grp, hash, sub);
      if (!entry || (now_ms >= entry->last_trigger_ms &&
                     now_ms - entry->last_trigger_ms >= cooldown_ms))
        continue;
      double parent_rate = store_query_effective_lower(
          grp, cands, cand_count, sub, length, hash, now_ms, half_life);
      if (parent_rate > 0.0 && candidate_rate < subsumption_ratio * parent_rate)
        return true;
    }
    return false;
  }
  for (size_t i = 0; i < grp->cooldown_count; i++) {
    const bishfpm_cooldown_entry_t *slot = &grp->cooldowns[i];
    if (now_ms >= slot->last_trigger_ms &&
        now_ms - slot->last_trigger_ms >= cooldown_ms) {
      continue; /* expired */
    }
    if (slot->item_count < subset_len && grp->cooldown_str) {
      const char *pat = grp->cooldown_str + slot->str_off;
      if (is_pattern_subset(pat, subset_items, subset_len)) {
        double parent_rate = store_query_effective_lower(
            grp, cands, cand_count, pat, slot->str_len, slot->hash, now_ms,
            half_life);
        if (parent_rate > 0.0 &&
            candidate_rate < subsumption_ratio * parent_rate) {
          return true; /* subsumed by active parent pattern */
        }
      }
    }
  }
  return false;
}

/* compute statistical lift of candidate subset */
static double compute_subset_lift(size_t subset_len, double p_rate,
                                  double group_rate, const double *marginals) {
  if (subset_len < 2 || group_rate <= 0.0 || p_rate <= 0.0) {
    return 1.0;
  }
  double r_indep = group_rate;
  bool needs_scaling = false;
  for (size_t i = 0; i < subset_len; i++) {
    double ir = marginals[i];
    if (ir <= 0.0) {
      return 1.0;
    }
    double share = ir / group_rate;
    r_indep *= share;
    if (!isnormal(share) || !isnormal(r_indep))
      needs_scaling = true;
  }
  if (!needs_scaling)
    return p_rate / r_indep;

  /* Preserve ordinary rounding above. For extreme counts, keep the binary
   * exponent separate so an underflowed expectation cannot turn lift into 1.
   * lift = (L / G) * product(G / I_i); all mantissa ratios stay bounded. */
  int exponent, group_exponent;
  double mantissa = frexp(p_rate, &exponent);
  double group_mantissa = frexp(group_rate, &group_exponent);
  mantissa /= group_mantissa;
  exponent -= group_exponent;
  for (size_t i = 0; i < subset_len; i++) {
    int item_exponent, adjustment;
    double item_mantissa = frexp(marginals[i], &item_exponent);
    mantissa *= group_mantissa / item_mantissa;
    exponent += group_exponent - item_exponent;
    mantissa = frexp(mantissa, &adjustment);
    exponent += adjustment;
  }
  /* at most 128 items keeps exponent arithmetic safely within int; only this
   * final scaling may underflow or overflow the actual lift value */
  return scalbn(mantissa, exponent);
}

/* context for combination evaluation */
typedef struct {
  bishfpm_t *engine;
  bishfpm_group_t *grp;
  const prepared_event_t *event;
  uint64_t timestamp_ms;
  double group_rate;
  double weight;
  bishfpm_trigger_cb cb;
  void *udata;
  int triggered_count;
  bool require_resident;
  bishfpm_store_count_t (*update_text)(void *, const char *, size_t, uint64_t,
                                       double, uint64_t);
} bishfpm_eval_ctx_t;

static bool candidate_promoted(bishfpm_eval_ctx_t *ctx, size_t order,
                               topk_result_t update) {
  if (update.replaced)
    ctx->engine->stats.pattern_replacements++;
  ctx->engine->stats.candidates_evaluated++;
  if ((ctx->require_resident && !update.present) ||
      order < ctx->engine->cfg.min_itemset_order ||
      !(update.lower >= ctx->engine->cfg.min_pattern_rate))
    return false;
  double fraction = ctx->group_rate > 0 ? update.lower / ctx->group_rate : 0;
  return fraction >= ctx->engine->cfg.promotion_fraction;
}

static void notify_candidate(bishfpm_eval_ctx_t *ctx,
                             const char *const *subset_items, size_t subset_len,
                             topk_result_t update, const char *pattern,
                             size_t pattern_len, uint64_t hash,
                             const double *marginals, size_t cand_count) {
  double p_rate = update.lower;
  double frac = ctx->group_rate > 0.0 ? (p_rate / ctx->group_rate) : 0.0;

  /* check statistical lift threshold if configured */
  double lift = 0.0;
  if (ctx->engine->cfg.min_lift > 0.0) {
    lift = compute_subset_lift(subset_len, p_rate, ctx->group_rate, marginals);
    if (lift < ctx->engine->cfg.min_lift) {
      ctx->engine->stats.triggers_suppressed++;
      return; /* lack of positive statistical correlation */
    }
  }

  /* check subsumption by active subset alerts */
  if (is_candidate_subsumed(ctx->grp, ctx->event->candidates, cand_count,
                            subset_items, subset_len, p_rate, ctx->timestamp_ms,
                            ctx->engine->cfg.trigger_cooldown_ms,
                            ctx->engine->cfg.subsumption_ratio,
                            ctx->engine->cfg.min_itemset_order,
                            ctx->engine->cfg.hash_seed,
                            ctx->engine->cfg.ewma_half_life_ms)) {
    ctx->engine->stats.triggers_suppressed++;
    return; /* subsumed by active parent pattern */
  }

  bool saturated = false;
  if (check_and_update_cooldown(
          ctx->grp, hash, pattern, (uint32_t)subset_len, ctx->timestamp_ms,
          ctx->engine->cfg.trigger_cooldown_ms, &saturated)) {
    ctx->engine->stats.triggers_suppressed++;
    if (saturated)
      ctx->engine->stats.cooldown_saturation++;
    return; /* cooldown active */
  }

  ctx->triggered_count++;
  ctx->engine->stats.triggers_emitted++;

  if (ctx->cb) {
    if (ctx->engine->cfg.min_lift <= 0.0)
      lift =
          compute_subset_lift(subset_len, p_rate, ctx->group_rate, marginals);
    bishfpm_trigger_t *trig = ctx->engine->workspace.trigger_buf;
    memcpy(trig->pattern, pattern, pattern_len + 1);
    bishfpm_itemset_format(pattern, trig->formatted, sizeof(trig->formatted));
    trig->pattern_rate = p_rate;
    trig->pattern_upper_bound = update.upper;
    trig->pattern_error = update.error;
    trig->group_rate = ctx->group_rate;
    trig->rate_fraction = frac;
    trig->lift = lift;
    trig->item_count = (uint32_t)subset_len;
    trig->timestamp = ctx->timestamp_ms;

    ctx->engine->stats.callbacks_delivered++;
    ctx->cb(ctx->grp->group_key, trig, ctx->udata);
  }
}

/* check whether sorted index sequence sup strictly contains sub */
static bool indices_strict_superset(const uint16_t *sup, uint16_t sup_len,
                                    const uint16_t *sub, uint16_t sub_len) {
  if (sup_len <= sub_len)
    return false;
  uint16_t i = 0, j = 0;
  while (i < sup_len && j < sub_len) {
    if (sup[i] < sub[j])
      i++;
    else if (sup[i] == sub[j]) {
      i++;
      j++;
    } else
      return false;
  }
  return j == sub_len;
}

static bool store_supports_genitor(const bishfpm_t *engine) {
  const store_extension_t *x = engine->store_config.extension;
  if (!x)
    return true;
  return (x->descriptor.capabilities & BISHFPM_STORE_GENITOR_INHERITANCE) != 0;
}

static topk_result_t update_text_candidate(bishfpm_eval_ctx_t *ctx,
                                           const char *pattern, size_t length,
                                           uint64_t hash) {
  if (ctx->update_text) {
    return store_extension_update_count(
        ctx->engine->store_config.extension,
        ctx->update_text(ctx->grp->store.state.extension, pattern, length, hash,
                         ctx->weight, ctx->timestamp_ms),
        hash);
  }
  topk_result_t update = topk_add_sized(ctx->grp->store.state.text, pattern,
                                        length, ctx->weight, ctx->timestamp_ms);
  bishfpm_pattern_pressure_t *p = &ctx->grp->pressure;
  p->candidates_evaluated++;
  if (ctx->weight == 0)
    p->zero_weight_queries++;
  else if (!update.accepted)
    p->rejected_updates++;
  else if (update.was_present)
    p->resident_updates++;
  else if (update.present)
    p->admissions++;
  else
    p->filtered_updates++;
  p->replacements += update.replaced;
  return update;
}

/* build root coalesced candidate E and collect unique proper intersections
 * E ∩ R into workspace->candidates[0..total-1] without mutating store or idx */
static size_t collect_wide_candidates(bishfpm_t *engine, bishfpm_group_t *grp,
                                      prepared_event_t *event, size_t elevated,
                                      uint64_t now, double effective_weight,
                                      double group_rate, uint32_t *stale_out,
                                      size_t *stale_count) {
  if (stale_count)
    *stale_count = 0;
  wide_candidate_t *cands = event->candidates;
  wide_candidate_t *root = &cands[0];

  /* serialize coalesced elevated set E into candidate slot 0 */
  size_t plen = 0;
  uint16_t e_count = (uint16_t)elevated;
  for (uint16_t i = 0; i < e_count; i++) {
    const prepared_item_t *item = &event->items[i];
    size_t need = (i ? 1U : 0U) + item->length;
    if (plen + need >= BISHFPM_MAX_PATTERN_LEN)
      return 0;
    if (i)
      root->pattern[plen++] = BISHFPM_ITEM_DELIM;
    memcpy(root->pattern + plen, item->key, item->length);
    plen += item->length;
    root->item_indices[i] = i;
  }
  root->pattern[plen] = '\0';
  root->pattern_len = (uint16_t)plen;
  root->item_count = e_count;
  root->hash = bishfpm_murmur3_64(root->pattern, plen, engine->cfg.hash_seed);
  root->genitor_lower = 0.0;
  root->inherited_lower = 0.0;
  root->live_genitor = 0.0;
  root->genitor_hash = 0;
  root->genitor_slot = 0;
  root->genitor_covered = false;

  /* collect unique proper intersections E ∩ R before upserting E */
  size_t extra = 0;
  if (grp->intersect && engine->cfg.max_intersections_per_event) {
    bool collect_genitor = store_supports_genitor(engine);
    bool collect_root_genitor = false;
    if (collect_genitor && intersect_max_item_count(grp->intersect) > e_count) {
      store_result_t rq =
          grp->store.config->ops->query_text(&grp->store, root->pattern, now);
      if (!rq.count.present) {
        collect_root_genitor = true;
      } else if (engine->cfg.closure_ratio > 0.0) {
        bool on_cooldown = false;
        if (engine->cfg.trigger_cooldown_ms > 0) {
          const bishfpm_cooldown_entry_t *cd =
              find_cooldown(grp, root->hash, root->pattern);
          if (cd &&
              (now < cd->last_trigger_ms ||
               now - cd->last_trigger_ms < engine->cfg.trigger_cooldown_ms))
            on_cooldown = true;
        }
        if (!on_cooldown) {
          intersect_genitor_state_t gs;
          intersect_lookup_genitor(grp->intersect, root->pattern,
                                   root->pattern_len, root->hash, now,
                                   engine->cfg.ewma_half_life_ms, &gs);
          if (gs.genitor_covered) {
            /* skip parent scan when resident root cannot reach promotion on
             * this event; bound by upper when a certified plugin may tighten
             * lower */
            double max_eff =
                rq.count.lower + effective_weight + gs.inherited_lower;
            if (engine->store_config.extension && rq.known &&
                isfinite(rq.count.upper)) {
              double tight_eff = rq.count.upper + effective_weight;
              if (tight_eff > max_eff)
                max_eff = tight_eff;
            }
            double bound = max_eff + 1e-12 * (1.0 + max_eff);
            double frac = group_rate > 0.0 ? bound / group_rate : 0.0;
            if (bound >= engine->cfg.min_pattern_rate &&
                frac >= engine->cfg.promotion_fraction) {
              collect_root_genitor = true;
            }
          }
        }
      }
    }
    extra = intersect_collect(
        grp->intersect, &grp->store, event->keys, event->lengths, event->hashes,
        e_count, engine->cfg.min_itemset_order,
        engine->cfg.max_intersections_per_event, collect_genitor,
        collect_root_genitor, now, engine->cfg.ewma_half_life_ms, cands,
        stale_out, stale_count);
  }
  return 1U + extra;
}

/* evaluate coalesced elevated set E plus bounded CICLAD resident intersections
 */
static void evaluate_wide_candidates(bishfpm_eval_ctx_t *ctx, size_t total) {
  bishfpm_t *engine = ctx->engine;
  prepared_event_t *event = &engine->workspace;
  wide_candidate_t *cands = event->candidates;
  bool genitor_ok = store_supports_genitor(engine);
  double half_life = engine->cfg.ewma_half_life_ms;

  /* pass 1: update store with pure evaluated-candidate weights only */
  for (size_t ci = 0; ci < total; ci++) {
    wide_candidate_t *c = &cands[ci];
    c->update = update_text_candidate(ctx, c->pattern, c->pattern_len, c->hash);
    c->inherited_lower = 0.0;
    c->live_genitor = 0.0;
    c->genitor_covered = false;
  }

  /* resolve live bounds, inherited support, and live parent support while
   * grp->intersect still holds the exact parent slots from intersect_collect */
  bool evicted[257];
  for (size_t ci = 0; ci < total; ci++) {
    wide_candidate_t *c = &cands[ci];
    evicted[ci] = false;
    if (total > 1 && c->update.present) {
      store_result_t live = ctx->grp->store.config->ops->query_text(
          &ctx->grp->store, c->pattern, ctx->timestamp_ms);
      if (!live.count.present) {
        c->update.present = false;
        evicted[ci] = true;
      } else {
        c->update.lower = live.count.lower;
        c->update.error = live.count.error;
        c->update.upper = isinf(live.count.error) ? INFINITY : live.count.upper;
      }
    }
    if (!c->update.present || !ctx->grp->intersect || !genitor_ok)
      continue;
    if (ctx->weight > 0.0 && c->update.accepted && !c->update.was_present) {
      /* cap inherited mass against retained prior history so plugins that
       * preserve lower bounds across eviction never double-count; preserve
       * genitor_covered even when the store already covers the parent */
      if (c->genitor_lower > 0.0) {
        c->genitor_covered = true;
        double extra = c->genitor_lower + ctx->weight - c->update.lower;
        c->inherited_lower = extra > 0.0 ? extra : 0.0;
      }
    } else {
      intersect_genitor_state_t gs;
      intersect_lookup_genitor(ctx->grp->intersect, c->pattern, c->pattern_len,
                               c->hash, ctx->timestamp_ms, half_life, &gs);
      c->inherited_lower = gs.inherited_lower;
      c->genitor_covered = gs.genitor_covered;
      /* reconcile inherited support if a certified plugin tightened its lower
       * bound beyond the decayed previous lower plus current event weight */
      if (gs.found && c->inherited_lower > 0.0) {
        double expected = gs.store_lower + ctx->weight;
        double tighten = c->update.lower - expected;
        if (tighten > 0.0) {
          c->inherited_lower -= tighten;
          if (c->inherited_lower < 0.0)
            c->inherited_lower = 0.0;
        }
      }
    }
    if (c->genitor_covered && c->genitor_lower > 0.0) {
      c->live_genitor = intersect_slot_live_effective(
          ctx->grp->intersect, &ctx->grp->store, c->genitor_slot,
          c->genitor_hash, ctx->timestamp_ms, half_life);
    }
  }

  /* pass 2: closure suppression and notification (largest to smallest);
   * grp->intersect stays intact until after pass 2 so active subsets not in
   * cands[] retain their inherited support during subsumption */
  const char *sub_items[BISHFPM_MAX_ITEMSET_ORDER];
  double marginals[BISHFPM_MAX_ITEMSET_ORDER];
  double closure = engine->cfg.closure_ratio;
  for (size_t ci = 0; ci < total; ci++) {
    wide_candidate_t *c = &cands[ci];
    topk_result_t eval_update = c->update;
    if (c->update.present && c->inherited_lower > 0.0) {
      eval_update.lower = c->update.lower + c->inherited_lower;
      eval_update.upper = INFINITY;
      eval_update.error = INFINITY;
    }
    if (!candidate_promoted(ctx, c->item_count, eval_update) || evicted[ci])
      continue;
    if (closure > 0.0 && eval_update.lower > 0.0) {
      bool closed_out = false;
      for (size_t si = 0; si < total; si++) {
        if (si == ci)
          continue;
        wide_candidate_t *sup = &cands[si];
        if (sup->item_count <= c->item_count || !sup->update.present)
          continue;
        if (!indices_strict_superset(sup->item_indices, sup->item_count,
                                     c->item_indices, c->item_count))
          continue;
        double sup_lower = sup->update.lower + sup->inherited_lower;
        if (sup_lower > 0.0 && sup_lower >= closure * eval_update.lower) {
          closed_out = true;
          break;
        }
      }
      /* honor closure against a live strict resident genitor only when both
       * sides carry comparable support and the genitor meets support */
      if (!closed_out && c->genitor_covered && c->live_genitor > 0.0 &&
          c->live_genitor <= eval_update.lower &&
          c->live_genitor >= closure * eval_update.lower &&
          c->live_genitor >= engine->cfg.min_pattern_rate) {
        double gfrac =
            ctx->group_rate > 0.0 ? c->live_genitor / ctx->group_rate : 0.0;
        if (gfrac >= engine->cfg.promotion_fraction)
          closed_out = true;
      }
      if (closed_out) {
        engine->stats.triggers_suppressed++;
        continue;
      }
    }
    for (uint16_t k = 0; k < c->item_count; k++) {
      uint16_t ei = c->item_indices[k];
      sub_items[k] = event->items[ei].key;
      marginals[k] = event->items[ei].marginal;
    }
    notify_candidate(ctx, sub_items, c->item_count, eval_update, c->pattern,
                     c->pattern_len, c->hash, marginals, total);
  }

  /* refresh shadow intersection index after pass-2 closure and subsumption */
  if (ctx->grp->intersect) {
    uint64_t slot_hashes[BISHFPM_MAX_ITEMSET_ORDER];
    uint16_t slot_offsets[BISHFPM_MAX_ITEMSET_ORDER];
    uint16_t slot_lengths[BISHFPM_MAX_ITEMSET_ORDER];
    for (size_t ci = 0; ci < total; ci++) {
      wide_candidate_t *c = &cands[ci];
      if (!c->update.present)
        continue;
      uint16_t off = 0;
      for (uint16_t k = 0; k < c->item_count; k++) {
        uint16_t ei = c->item_indices[k];
        if (k)
          off++;
        slot_hashes[k] = event->hashes[ei];
        slot_offsets[k] = off;
        slot_lengths[k] = (uint16_t)event->lengths[ei];
        off = (uint16_t)(off + slot_lengths[k]);
      }
      double eff_lower = c->update.lower + c->inherited_lower;
      intersect_upsert(ctx->grp->intersect, &ctx->grp->store, c->pattern,
                       c->pattern_len, c->hash, slot_hashes, slot_offsets,
                       slot_lengths, c->item_count, eff_lower, c->update.lower,
                       c->inherited_lower, c->genitor_covered,
                       ctx->timestamp_ms, half_life);
    }
  }
}

static int compare_prepared_items(const void *a, const void *b) {
  const prepared_item_t *x = a, *y = b;
  return strcmp(x->key, y->key);
}

/* pure preparation: validates and canonicalizes input items before group state
 */
static int prepare_event(bishfpm_t *engine, const char *const *items,
                         size_t num_items, prepared_event_t *event) {
  size_t valid = 0;
  for (size_t i = 0; i < num_items; i++) {
    if (!items[i] || !items[i][0])
      continue;
    size_t length = strnlen(items[i], BISHFPM_MAX_ITEM_LEN);
    if (length >= BISHFPM_MAX_ITEM_LEN ||
        memchr(items[i], BISHFPM_ITEM_DELIM, length))
      return -1;
    event->items[valid++] = (prepared_item_t){items[i], length, 0, 0, false};
  }
  qsort(event->items, valid, sizeof(*event->items), compare_prepared_items);
  event->count = 0;
  for (size_t i = 0; i < valid; i++) {
    if (i && strcmp(event->items[i].key, event->items[i - 1].key) == 0)
      continue;
    size_t n = event->count++;
    event->items[n] = event->items[i];
    event->items[n].hash = bishfpm_murmur3_64(
        event->items[n].key, event->items[n].length, engine->cfg.hash_seed);
    event->keys[n] = event->items[n].key;
    event->lengths[n] = event->items[n].length;
    event->hashes[n] = event->items[n].hash;
  }
  return event->count ? 1 : 0;
}

int bishfpm_add_event_weighted(bishfpm_t *engine, const char *group_key,
                               uint64_t timestamp_ms, const char *const *items,
                               size_t num_items, uint32_t weight,
                               bishfpm_trigger_cb cb, void *udata) {
  if (!engine)
    return -1;
  engine->stats.events_total++;
  /* these exits never acquire or release the outer call's busy guard */
  if (!group_key || (!items && num_items) || engine->busy) {
    engine->rejected[engine->busy ? REJECT_REENTRANT : REJECT_INVALID]++;
    engine->stats.events_rejected++;
    return -1;
  }
  if (num_items > engine->cfg.max_event_items) {
    engine->rejected[REJECT_EVENT_ITEMS]++;
    engine->stats.events_rejected++;
    engine->stats.budget_rejections++;
    return -1;
  }
  if (!group_key[0] || strnlen(group_key, BISHFPM_MAX_GROUP_KEY_LEN) >=
                           BISHFPM_MAX_GROUP_KEY_LEN) {
    engine->rejected[REJECT_INVALID]++;
    engine->stats.events_rejected++;
    return -1;
  }
  if (!num_items || !weight) {
    engine->stats.events_noop++;
    return 0;
  }
  engine->busy = true;
  uint64_t memory_denials = engine->memory.denials;
  bool budget_rejection = false;
  rejection_reason_t reason = REJECT_INVALID;
  int result = -1;
  prepared_event_t *event = &engine->workspace;
  int prepared = prepare_event(engine, items, num_items, event);
  if (prepared <= 0) {
    result = prepared;
    if (!prepared)
      engine->stats.events_noop++;
    goto finalize;
  }

  /* reserve all fallible group and facet storage before committing counters */
  size_t old_group_count = engine->group_count;
  reason = REJECT_ALLOCATION;
  bishfpm_group_t *grp = get_or_create_group(engine, group_key, &reason);
  if (!grp) {
    budget_rejection = reason == REJECT_GROUPS;
    goto finalize;
  }
  store_reservation_t store_reservation = {0};
  uint64_t now = effective_time(timestamp_ms, grp->max_time_ms);
  double fast_half = engine->cfg.ewma_half_life_ms;
  double slow_half = effective_slow_half(&engine->cfg);
  double effective_weight =
      decay_since((double)weight, timestamp_ms, now, fast_half);
  double slow_weight =
      slow_half > 0.0
          ? decay_since((double)weight, timestamp_ms, now, slow_half)
          : 0.0;
  size_t raw_count = event->count;
  size_t raw_len = raw_count ? raw_count - 1 : 0;
  for (size_t i = 0; i < raw_count; i++)
    raw_len += event->lengths[i];
  bool need_preflight = raw_count > engine->cfg.max_itemset_order ||
                        raw_len >= BISHFPM_MAX_PATTERN_LEN;
  bool may_grow_pool =
      !engine->store_config.extension && effective_weight > 0.0 &&
      grp->store.state.text && !grp->store.state.text->arena_backed &&
      grp->store.state.text->str_cap < grp->store.state.text->str_max_cap;
  bool record_undo =
      need_preflight || engine->store_config.extension != NULL || may_grow_pool;
  facet_reservation_t facet_res = {0};
  if (!facet_table_prepare(grp->facets, event->keys, event->lengths, raw_count,
                           now, slow_half, &facet_res)) {
    reason = REJECT_ALLOCATION;
    if (engine->group_count != old_group_count) {
      free_group_resources(grp);
      engine->group_count--;
    }
    goto finalize;
  }

  /* stage 1: compute provisional group rates and update facets once;
   * undo logs guarantee exact zero-mutation rollback on any rejection */
  bishfpm_rate_t next_gf = grp->group_rate;
  bishfpm_rate_t next_gs = grp->group_slow_rate;
  double group_rate =
      bishfpm_rate_update_weighted(&next_gf, now, fast_half, effective_weight);
  double group_slow =
      slow_half > 0.0
          ? bishfpm_rate_update_weighted(&next_gs, now, slow_half, slow_weight)
          : 0.0;
  uint64_t elapsed = grp->first_time_set && now > grp->first_time_ms
                         ? now - grp->first_time_ms
                         : 0;
  size_t elevated = 0, elevated_len = 0;
  for (size_t i = 0; i < raw_count; i++) {
    prepared_item_t *item = &event->items[i];
    item->elevated = false;
    facet_update_t u = facet_table_update(
        grp->facets, item->key, item->length, item->hash, effective_weight,
        slow_weight, now, fast_half, slow_half,
        record_undo ? &event->facet_undo[i] : NULL);
    if (u.dropped || (!u.present && effective_weight > 0.0))
      continue;
    item->marginal = u.fast_upper;
    double share = group_rate > 0.0 ? u.fast_lower / group_rate : 0.0;
    if (u.fast_lower < engine->cfg.item_rate_threshold)
      continue;
    if (engine->cfg.item_share_threshold > 0.0 &&
        share < engine->cfg.item_share_threshold)
      continue;
    if (slow_half > 0.0) {
      if (engine->cfg.surge_mode == BISHFPM_SURGE_BURST) {
        double q_req = fmax(
            engine->cfg.promotion_fraction,
            group_rate > 0.0 ? engine->cfg.min_pattern_rate / group_rate : 0.0);
        if (!facet_burst_passes(u.fast_lower, u.slow_rate, group_rate,
                                group_slow, 0.5 * q_req))
          continue;
      } else {
        double surge = facet_surge_score(engine->cfg.surge_mode, u.fast_lower,
                                         u.slow_rate, group_rate, group_slow,
                                         elapsed, fast_half, slow_half);
        if (surge < engine->cfg.item_surge_ratio)
          continue;
      }
    }
    item->elevated = true;
    elevated_len += (elevated ? 1U : 0U) + item->length;
    elevated++;
  }

  /* compact elevated items so plugin prepare and candidate collection see the
   * exact coalesced identity E */
  size_t compacted = 0;
  for (size_t i = 0; i < raw_count; i++) {
    if (event->items[i].elevated) {
      event->items[compacted] = event->items[i];
      event->keys[compacted] = event->items[compacted].key;
      event->lengths[compacted] = event->items[compacted].length;
      event->hashes[compacted] = event->items[compacted].hash;
      compacted++;
    }
  }
  event->count = compacted;

  bool over_order = elevated > engine->cfg.max_itemset_order;
  bool over_len = elevated >= engine->cfg.min_itemset_order &&
                  elevated_len >= BISHFPM_MAX_PATTERN_LEN;

  /* collect exact host-selected candidates before plugin prepare_event or topk
   * string reservation, without mutating intersect or store; defer stale-slot
   * eviction until after commit */
  size_t total_candidates = 0;
  uint32_t stale_slots[512];
  size_t stale_count = 0;
  const char *cand_pats[257];
  size_t cand_lens[257];
  uint64_t cand_hashes[257];
  if (!over_order && !over_len && elevated >= engine->cfg.min_itemset_order) {
    total_candidates = collect_wide_candidates(
        engine, grp, event, elevated, now, effective_weight, group_rate,
        stale_slots, &stale_count);
    for (size_t ci = 0; ci < total_candidates; ci++) {
      cand_pats[ci] = event->candidates[ci].pattern;
      cand_lens[ci] = event->candidates[ci].pattern_len;
      cand_hashes[ci] = event->candidates[ci].hash;
    }
  }

  if (engine->store_config.extension) {
    store_extension_t *x = engine->store_config.extension;
    bishfpm_store_event_t view = {event->keys,
                                  event->lengths,
                                  elevated,
                                  now,
                                  effective_weight,
                                  engine->cfg.min_itemset_order,
                                  engine->cfg.max_itemset_order,
                                  total_candidates ? cand_pats : NULL,
                                  total_candidates ? cand_lens : NULL,
                                  total_candidates};
    int store_ready = x->descriptor.prepare_event(
        grp->store.state.extension, &view, &store_reservation.token);
    if (store_ready != 1) {
      facet_table_undo(grp->facets, event->facet_undo, raw_count);
      facet_table_rollback(grp->facets, &facet_res);
      reason = store_ready == 0 ? REJECT_CANDIDATES : REJECT_ALLOCATION;
      budget_rejection = store_ready == 0;
      if (engine->group_count != old_group_count) {
        free_group_resources(grp);
        engine->group_count--;
      }
      goto finalize;
    }
  }

  if (over_order || over_len) {
    facet_table_undo(grp->facets, event->facet_undo, raw_count);
    facet_table_rollback(grp->facets, &facet_res);
    if (engine->store_config.extension)
      store_cancel(&grp->store, &store_reservation);
    reason = over_order ? REJECT_CANDIDATES : REJECT_PATTERN_LENGTH;
    budget_rejection = over_order;
    if (engine->group_count != old_group_count) {
      free_group_resources(grp);
      engine->group_count--;
    }
    goto finalize;
  }

  if (may_grow_pool && total_candidates) {
    if (!topk_str_reserve_batch(grp->store.state.text, cand_pats, cand_lens,
                                cand_hashes, total_candidates, effective_weight,
                                now, event->topk_scratch,
                                event->topk_scratch_bytes)) {
      facet_table_undo(grp->facets, event->facet_undo, raw_count);
      facet_table_rollback(grp->facets, &facet_res);
      reason = REJECT_ALLOCATION;
      if (engine->group_count != old_group_count) {
        free_group_resources(grp);
        engine->group_count--;
      }
      goto finalize;
    }
  }

  if (engine->store_config.extension)
    store_commit(&grp->store, &store_reservation);
  if (!grp->first_time_set) {
    grp->first_time_ms = now;
    grp->first_time_set = true;
  }
  grp->max_time_ms = now;
  grp->group_rate = next_gf;
  grp->group_slow_rate = next_gs;
  engine->stats.events_accepted++;
  if (stale_count)
    intersect_evict_slots(grp->intersect, stale_slots, stale_count);
  result = 0;
  if (total_candidates) {
    bishfpm_eval_ctx_t ctx = {
        engine,
        grp,
        event,
        now,
        group_rate,
        effective_weight,
        cb,
        udata,
        0,
        engine->store_config.sketch_width || engine->store_config.extension,
        engine->store_config.extension
            ? ((store_extension_t *)engine->store_config.extension)
                  ->descriptor.update_text
            : NULL};
    evaluate_wide_candidates(&ctx, total_candidates);
    result = ctx.triggered_count;
  }
  if (engine->store_config.extension)
    store_finish(&grp->store, &store_reservation);
finalize:
  if (result < 0) {
    if (engine_budget(engine) && engine->memory.denials != memory_denials) {
      budget_rejection = true;
      engine->memory.event_rejections++;
    }
    engine->rejected[reason]++;
    engine->stats.events_rejected++;
    if (budget_rejection)
      engine->stats.budget_rejections++;
  }
  engine->busy = false;
  return result;
}

/* ingest event with default weight 1 */
int bishfpm_add_event(bishfpm_t *engine, const char *group_key,
                      uint64_t timestamp_ms, const char *const *items,
                      size_t num_items, bishfpm_trigger_cb cb, void *udata) {
  return bishfpm_add_event_weighted(engine, group_key, timestamp_ms, items,
                                    num_items, 1, cb, udata);
}

double bishfpm_group_rate(bishfpm_t *engine, const char *key, uint64_t now_ms) {
  bishfpm_group_t *grp = find_group(engine, key, NULL);
  return grp ? bishfpm_rate_query(&grp->group_rate,
                                  effective_time(now_ms, grp->max_time_ms),
                                  engine->cfg.ewma_half_life_ms)
             : 0;
}

double bishfpm_item_rate(bishfpm_t *engine, const char *key, const char *item,
                         uint64_t now_ms) {
  bishfpm_group_t *grp = find_group(engine, key, NULL);
  if (!grp || !item)
    return 0.0;
  uint64_t eff = effective_time(now_ms, grp->max_time_ms);
  return facet_table_query(grp->facets, item, eff,
                           engine->cfg.ewma_half_life_ms);
}

static bool query_pattern(const bishfpm_t *engine, const char *name,
                          const char *pattern, uint64_t now,
                          store_result_t *out) {
  if (!engine || !name || !pattern || !pattern[0] ||
      strnlen(pattern, BISHFPM_MAX_PATTERN_LEN) >= BISHFPM_MAX_PATTERN_LEN)
    return false;
  const bishfpm_group_t *g = find_group(engine, name, NULL);
  if (!g) {
    *out = (store_result_t){{0}, true};
    return true;
  }
  now = effective_time(now, g->max_time_ms);
  *out = g->store.config->ops->query_text(&g->store, pattern, now);
  return true;
}

int bishfpm_pattern_bounds(bishfpm_t *engine, const char *name,
                           const char *pattern, uint64_t now,
                           bishfpm_count_bounds_t *out) {
  store_result_t r;
  if (!out || !query_pattern(engine, name, pattern, now, &r))
    return 0;
  bool heuristic = isinf(r.count.error);
  *out = (bishfpm_count_bounds_t){heuristic ? 0 : r.count.lower,
                                  heuristic ? INFINITY : r.count.upper,
                                  r.count.present, r.known};
  return 1;
}

double bishfpm_pattern_rate(bishfpm_t *engine, const char *key,
                            const char *pattern, uint64_t now_ms) {
  store_result_t r;
  return query_pattern(engine, key, pattern, now_ms, &r) ? r.count.upper : 0;
}

/* keep all surviving-group maintenance identical in both prune paths */
static void prune_group(bishfpm_t *engine, bishfpm_group_t *group,
                        uint64_t now_ms, double min_rate, double gr) {
  uint64_t effective = effective_time(now_ms, group->max_time_ms);
  double slow_half = effective_slow_half(&engine->cfg);
  group->max_time_ms = effective;
  group->group_rate.rate = gr;
  group->group_rate.last_time_ms = effective;
  if (slow_half > 0.0 && group->group_slow_rate.initialized) {
    group->group_slow_rate.rate =
        bishfpm_rate_query(&group->group_slow_rate, effective, slow_half);
    group->group_slow_rate.last_time_ms = effective;
  }
  size_t ip =
      facet_table_prune(group->facets, effective, engine->cfg.ewma_half_life_ms,
                        slow_half, min_rate);
  engine->stats.items_pruned += ip;
  group->store.config->ops->prune(&group->store, effective, min_rate);
  if (group->intersect)
    intersect_prune(group->intersect, &group->store, effective);
  if (group->cooldown_count && effective >= group->cooldown_oldest_ms &&
      effective - group->cooldown_oldest_ms >= engine->cfg.trigger_cooldown_ms)
    cooldown_maintain(group, group->cooldown_cap, effective,
                      engine->cfg.trigger_cooldown_ms, true);
}

static size_t group_retained_items(const bishfpm_group_t *group) {
  return facet_table_item_count(group->facets);
}

/* Budget exhaustion must not prevent group retirement. A denied compaction
 * can keep the old capacity while releasing weak groups and repairing probes.
 */
static size_t prune_groups_in_place(bishfpm_t *engine, uint64_t now,
                                    double cutoff) {
  size_t removed = 0, mask = engine->group_cap - 1;
  for (size_t i = 0; i < engine->group_cap;) {
    bishfpm_group_t *group = &engine->groups[i];
    if (!group->group_key) {
      i++;
      continue;
    }
    double rate = bishfpm_rate_query(&group->group_rate,
                                     effective_time(now, group->max_time_ms),
                                     engine->cfg.ewma_half_life_ms);
    if (rate >= cutoff) {
      prune_group(engine, group, now, cutoff, rate);
      i++;
      continue;
    }
    engine->stats.items_pruned += group_retained_items(group);
    engine->stats.groups_pruned++;
    pressure_add(&engine->pressure, &group->pressure);
    free_group_resources(group);
    engine->group_count--;
    removed++;
    size_t hole = i;
    for (size_t probe = (i + 1) & mask; engine->groups[probe].group_key;
         probe = (probe + 1) & mask) {
      size_t home = engine->groups[probe].hash & mask;
      if (((probe - home) & mask) >= ((probe - hole) & mask)) {
        engine->groups[hole] = engine->groups[probe];
        hole = probe;
      }
    }
    memset(&engine->groups[hole], 0, sizeof(engine->groups[hole]));
  }
  return removed;
}

/* prune inactive groups and items */
size_t bishfpm_prune(bishfpm_t *engine, uint64_t now_ms, double min_rate) {
  if (!engine || engine->group_count == 0 || !isfinite(min_rate) ||
      min_rate <= 0) {
    return 0;
  }
  if (engine->busy) {
    return 0;
  }
  engine->busy = true;

  size_t pruned = 0;
  size_t survivors = 0;

  for (size_t i = 0; i < engine->group_cap; i++) {
    if (!engine->groups[i].group_key) {
      continue;
    }
    double gr = bishfpm_rate_query(
        &engine->groups[i].group_rate,
        effective_time(now_ms, engine->groups[i].max_time_ms),
        engine->cfg.ewma_half_life_ms);
    if (gr < min_rate) {
      pruned++;
    } else {
      survivors++;
    }
  }

  size_t new_cap =
      next_pow2(survivors * 2 < INITIAL_GROUP_CAPACITY ? INITIAL_GROUP_CAPACITY
                                                       : survivors * 2);
  if (new_cap == engine->group_cap) {
    if (!pruned) {
      for (size_t i = 0; i < engine->group_cap; i++) {
        bishfpm_group_t *group = &engine->groups[i];
        if (!group->group_key)
          continue;
        double gr = bishfpm_rate_query(
            &group->group_rate, effective_time(now_ms, group->max_time_ms),
            engine->cfg.ewma_half_life_ms);
        prune_group(engine, group, now_ms, min_rate, gr);
      }
      engine->busy = false;
      return 0;
    }
    size_t removed = prune_groups_in_place(engine, now_ms, min_rate);
    engine->busy = false;
    return removed;
  }
  bishfpm_group_t *new_groups =
      new_cap && new_cap <= SIZE_MAX / sizeof(bishfpm_group_t)
          ? memory_calloc(engine_budget(engine), new_cap,
                          sizeof(bishfpm_group_t))
          : NULL;
  if (!new_groups) {
    size_t removed = prune_groups_in_place(engine, now_ms, min_rate);
    engine->busy = false;
    return removed;
  }

  size_t mask = new_cap - 1;
  for (size_t i = 0; i < engine->group_cap; i++) {
    if (!engine->groups[i].group_key) {
      continue;
    }
    double gr = bishfpm_rate_query(
        &engine->groups[i].group_rate,
        effective_time(now_ms, engine->groups[i].max_time_ms),
        engine->cfg.ewma_half_life_ms);
    if (gr < min_rate) {
      engine->stats.items_pruned += group_retained_items(&engine->groups[i]);
      pressure_add(&engine->pressure, &engine->groups[i].pressure);
      free_group_resources(&engine->groups[i]);
      engine->stats.groups_pruned++;
    } else {
      prune_group(engine, &engine->groups[i], now_ms, min_rate, gr);
      size_t idx = (size_t)(engine->groups[i].hash & mask);
      while (new_groups[idx].group_key) {
        idx = (idx + 1) & mask;
      }
      new_groups[idx] = engine->groups[i];
    }
  }

  memory_free(engine_budget(engine), engine->groups,
              engine->group_cap * sizeof(*engine->groups));
  engine->groups = new_groups;
  engine->group_cap = new_cap;
  engine->group_count = survivors;
  engine->busy = false;

  return pruned;
}

int bishfpm_get_pattern_pressure(const bishfpm_t *engine, const char *name,
                                 bishfpm_pattern_pressure_t *out) {
  if (!engine || !out || engine->store_config.extension)
    return 0;
  bishfpm_pattern_pressure_t result = engine->pressure;
  result.resident_patterns = result.resident_capacity = 0;
  if (name) {
    const bishfpm_group_t *group = find_group(engine, name, NULL);
    if (!group)
      return 0;
    result = group->pressure;
    result.resident_patterns =
        group->store.config->ops->snapshot(&group->store).residents;
    result.resident_capacity = engine->cfg.topk_k;
  } else {
    for (size_t i = 0; i < engine->group_cap; i++) {
      if (!engine->groups[i].group_key)
        continue;
      pressure_add(&result, &engine->groups[i].pressure);
      result.resident_patterns +=
          engine->store_config.ops->snapshot(&engine->groups[i].store)
              .residents;
      result.resident_capacity += engine->cfg.topk_k;
    }
  }
  *out = result;
  return 1;
}

int bishfpm_get_vocabulary_stats(const bishfpm_t *engine, const char *name,
                                 bishfpm_vocabulary_stats_t *out) {
  if (!engine || !name || !out)
    return 0;
  const bishfpm_group_t *g = find_group(engine, name, NULL);
  if (!g)
    return 0;
  size_t retained = facet_table_item_count(g->facets);
  size_t limit =
      (size_t)engine->cfg.max_facets_per_group * engine->cfg.facet_capacity;
  *out = (bishfpm_vocabulary_stats_t){retained, limit,
                                      limit > retained ? limit - retained : 0};
  return 1;
}

void bishfpm_get_memory_stats(const bishfpm_t *engine,
                              bishfpm_memory_stats_t *out) {
  if (!engine || !out)
    return;
  *out = (bishfpm_memory_stats_t){0};
  out->mode = engine->options.memory_mode;
  out->limit_bytes = engine->cfg.max_memory_bytes;
  if (out->mode == BISHFPM_MEMORY_DYNAMIC) {
    out->current_bytes = engine->memory.current;
    out->peak_bytes = engine->memory.peak;
    out->allocation_denials = engine->memory.denials;
    out->event_rejections = engine->memory.event_rejections;
  } else {
    bishfpm_stats_t stats;
    bishfpm_get_stats(engine, &stats);
    out->current_bytes = stats.memory_current_bytes;
  }
}

/* query engine statistics */
void bishfpm_get_stats(const bishfpm_t *engine, bishfpm_stats_t *out) {
  if (!engine || !out) {
    return;
  }
  *out = engine->stats;
  out->active_groups = engine->group_count;
  out->memory_current_bytes =
      sizeof(*engine) + engine->group_cap * sizeof(*engine->groups) +
      workspace_bytes(&engine->cfg, engine->store_config.extension != NULL);
  if (engine->store_config.extension) {
    const store_extension_t *x = engine->store_config.extension;
    out->memory_current_bytes += sizeof(*x) + x->bytes;
  }
  for (size_t i = 0; i < engine->group_cap; i++) {
    const bishfpm_group_t *g = &engine->groups[i];
    if (!g->group_key)
      continue;
    out->memory_current_bytes +=
        strlen(g->group_key) + 1 +
        g->cooldown_cap *
            (sizeof(bishfpm_cooldown_entry_t) + 2 * sizeof(uint32_t)) +
        g->cooldown_str_cap + facet_table_current_bytes(g->facets) +
        intersect_current_bytes(g->intersect) +
        g->store.config->ops->snapshot(&g->store).bytes;
  }
}

void bishfpm_get_rejection_stats(const bishfpm_t *engine,
                                 bishfpm_rejection_stats_t *out) {
  if (!engine || !out)
    return;
  *out = (bishfpm_rejection_stats_t){engine->rejected[REJECT_INVALID],
                                     engine->rejected[REJECT_REENTRANT],
                                     engine->rejected[REJECT_EVENT_ITEMS],
                                     engine->rejected[REJECT_PATTERN_LENGTH],
                                     engine->rejected[REJECT_CANDIDATES],
                                     engine->rejected[REJECT_GROUPS],
                                     engine->rejected[REJECT_ALLOCATION]};
}

/* query library version */
const char *bishfpm_version(void) { return BISHFPM_VERSION_STRING; }

int bishfpm_get_store_description(const bishfpm_t *e,
                                  bishfpm_store_description_t *out) {
  if (!e || !out || out->abi_version != BISHFPM_STORE_ABI_V2 ||
      out->struct_size < sizeof(*out) || !e->store_config.extension)
    return 0;
  const store_extension_t *x = e->store_config.extension;
  uint32_t size = out->struct_size;
  *out = (bishfpm_store_description_t){BISHFPM_STORE_ABI_V2,         size,
                                       x->descriptor.representation, 0,
                                       x->descriptor.capabilities,   x->plan};
  return 1;
}
int bishfpm_get_store_snapshot(const bishfpm_t *e, const char *name,
                               uint32_t size, bishfpm_store_snapshot_t *out) {
  if (!e || !name || !out || size < sizeof(*out) || !e->store_config.extension)
    return 0;
  const bishfpm_group_t *g = find_group(e, name, NULL);
  if (!g)
    return 0;
  const store_extension_t *x = e->store_config.extension;
  bishfpm_store_snapshot_t result = {0};
  x->descriptor.snapshot(g->store.state.extension, &result);
  *out = result;
  return 1;
}
