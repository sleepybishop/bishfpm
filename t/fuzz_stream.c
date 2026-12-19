#include "bishfpm_heavykeeper.h"
#include "bishfpm_uss.h"
#include "bishfpm_wavingsketch.h"
#include "examples/exact_store.h"
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
static void alert(const char *g, const bishfpm_trigger_t *t, void *ud) {
  (void)g;
  int heuristic = ud ? *(const int *)ud : 0;
  assert(isfinite(t->pattern_rate) && isfinite(t->group_rate));
  assert(t->inherited_lower_bound >= 0 && isfinite(t->effective_pattern_rate));
  assert(t->effective_pattern_rate ==
         t->pattern_rate + t->inherited_lower_bound);
  if (!heuristic) {
    assert(isfinite(t->pattern_upper_bound) && isfinite(t->pattern_error));
    assert(t->pattern_rate <= t->pattern_upper_bound);
  }
  assert(t->pattern_rate >= 0 && (heuristic || t->rate_fraction <= 1.000001));
  assert(memchr(t->pattern, 0, sizeof(t->pattern)));
}
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (!size)
    return 0;
  unsigned selector = *data++;
  unsigned store = selector % 6;
  size--;
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.max_groups = 4;
  c.enable_genitor_inheritance = (selector & 8) != 0;
  c.topk_k = 8;
  c.max_event_items = 8;
  c.item_rate_threshold = c.min_pattern_rate = c.promotion_fraction = 0;
  c.surge_mode = (bishfpm_surge_mode_t)((selector >> 5) & 3);
  if (c.surge_mode == BISHFPM_SURGE_BURST)
    c.promotion_fraction = 0.1;
  c.item_surge_ratio = 2.0;
  c.facet_delimiter = (selector & 16) ? '=' : '\0';
  c.max_facets_per_group = 4;
  c.facet_capacity = 8;
  c.intersection_capacity = 8;
  c.max_intersections_per_event = 4;
  c.min_itemset_order = 1;
  c.max_itemset_order = 8;
  c.trigger_cooldown_ms = 10;
  c.closure_ratio = .9;
  c.subsumption_ratio = .8;
  bishfpm_options_t engine_options;
  bishfpm_options_default(&engine_options);
  if (selector & 128) {
    engine_options.memory_mode = BISHFPM_MEMORY_DYNAMIC;
    c.max_memory_bytes = 512U << 10;
  }
  bishfpm_t *e;
  if (store == 5) {
    bishfpm_wavingsketch_options_t settings = {3, 2};
    bishfpm_store_engine_options_t options;
    bishfpm_store_engine_options_default(&options);
    options.memory_mode = engine_options.memory_mode;
    options.notification_capacity = c.topk_k;
    e = bishfpm_create_with_store(&c, &options, &bishfpm_wavingsketch_store,
                                  &settings, sizeof(settings));
  } else if (store == 4) {
    bishfpm_uss_options_t settings = {8, selector};
    bishfpm_store_engine_options_t options;
    bishfpm_store_engine_options_default(&options);
    options.memory_mode = engine_options.memory_mode;
    options.notification_capacity = c.topk_k;
    e = bishfpm_create_with_store(&c, &options, &bishfpm_uss_store, &settings,
                                  sizeof(settings));
  } else if (store == 3) {
    bishfpm_heavykeeper_options_t settings = {8, 1, 3, .95};
    bishfpm_store_engine_options_t options;
    bishfpm_store_engine_options_default(&options);
    options.memory_mode = engine_options.memory_mode;
    options.notification_capacity = c.topk_k;
    e = bishfpm_create_with_store(&c, &options, &bishfpm_heavykeeper_store,
                                  &settings, sizeof(settings));
  } else if (store == 2) {
    exact_store_options_t backend = {16, BISHFPM_STORE_TEXT, "fuzz"};
    bishfpm_store_engine_options_t options;
    bishfpm_store_engine_options_default(&options);
    options.memory_mode = engine_options.memory_mode;
    options.notification_capacity = c.topk_k;
    e = bishfpm_create_with_store(&c, &options, &exact_text_store, &backend,
                                  sizeof(backend));
  } else {
    if (store == 1) {
      engine_options.store = BISHFPM_STORE_FSS;
      engine_options.sketch_width = 17;
    }
    e = bishfpm_create_with_options(&c, &engine_options);
  }
  if (!e)
    return 0;
  int heuristic = store >= 3;
  uint64_t t = 0;
  while (size >= 4) {
    unsigned op = data[0], n = data[1] % 9, w = data[2];
    t += data[3];
    data += 4;
    size -= 4;
    char keys[8][32];
    const char *items[8];
    for (unsigned i = 0; i < n; i++) {
      size_t len = size ? data[0] % 31 : 0;
      if (len > size)
        len = size;
      memcpy(keys[i], data, len);
      keys[i][len] = 0;
      items[i] = keys[i];
      data += len;
      size -= len;
    }
    const char *group = (op & 1) ? "a" : "b";
    uint64_t event_time = (op & 2) ? t / 2 : t;
    if (op & 4)
      bishfpm_prune(e, event_time, .01);
    else
      bishfpm_add_event_weighted(e, group, event_time, items, n, w, alert,
                                 &heuristic);
    bishfpm_stats_t st;
    bishfpm_get_stats(e, &st);
    assert(st.memory_current_bytes <= st.memory_bound_bytes);
    assert(st.active_groups <= 4 &&
           st.memory_bound_bytes <= c.max_memory_bytes);
    assert(st.events_total ==
           st.events_accepted + st.events_rejected + st.events_noop);
    bishfpm_memory_stats_t memory;
    bishfpm_get_memory_stats(e, &memory);
    assert(memory.current_bytes == st.memory_current_bytes);
    if (memory.mode == BISHFPM_MEMORY_DYNAMIC)
      assert(memory.current_bytes <= memory.peak_bytes &&
             memory.peak_bytes <= memory.limit_bytes);
    bishfpm_rejection_stats_t reasons;
    bishfpm_get_rejection_stats(e, &reasons);
    assert(reasons.invalid_input + reasons.event_items_limit +
               reasons.pattern_length_limit + reasons.candidate_limit +
               reasons.group_limit + reasons.allocation_failure +
               reasons.reentrant ==
           st.events_rejected);
  }
  bishfpm_free(e);
  return 0;
}
