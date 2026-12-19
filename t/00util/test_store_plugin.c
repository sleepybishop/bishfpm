#include "examples/exact_store.h"
#include "plugin_test.h"

static const char *ab[] = {"a", "b"};
static const char *abc[] = {"a", "b", "c"};
static const char *keys[] = {"a", "b", "c", "d", "e", "f"};
static const char *patterns[] = {"a\037b", "a\037c", "b\037c"};
static bishfpm_config_t config(void) {
  bishfpm_config_t c = mining();
  c.max_itemset_order = 2;
  c.min_pattern_rate = 0;
  c.intersection_capacity = 0;
  return c;
}
static bishfpm_t *create(bishfpm_config_t *c, int dynamic, unsigned capacity) {
  exact_store_options_t s = {capacity, BISHFPM_STORE_TEXT,
                             "owned configuration"};
  return create_with_options(&exact_text_store, c, &s, sizeof(s), dynamic);
}
static void check_count(bishfpm_t *e, const char *p, uint64_t time,
                        long double expected) {
  bishfpm_count_bounds_t b;
  assert(bishfpm_pattern_bounds(e, "g", p, time, &b) && b.known);
  close_to(b.lower, expected);
  close_to(b.upper, expected);
  close_to(bishfpm_pattern_rate(e, "g", p, time), expected);
}
static void accounting(bishfpm_t *e) {
  bishfpm_stats_t s;
  bishfpm_memory_stats_t m;
  bishfpm_get_stats(e, &s);
  bishfpm_get_memory_stats(e, &m);
  assert(s.memory_current_bytes == m.current_bytes);
  assert(m.current_bytes <= s.memory_bound_bytes);
  assert(s.memory_bound_bytes <= m.limit_bytes);
  if (m.mode == BISHFPM_MEMORY_DYNAMIC)
    assert(m.current_bytes <= m.peak_bytes && m.peak_bytes <= m.limit_bytes);
}
static void failures(int dynamic) {
  bishfpm_config_t c = config();
  unsigned constructor_failures = 0, event_failures = 0;
  for (long fault = 0; fault < 16; fault++) {
    calls = 0;
    fail_at = fault;
    bishfpm_t *e = create(&c, dynamic, 16);
    fail_at = -1;
    if (!e) {
      constructor_failures++;
      continue;
    }
    assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
    accounting(e);
    bishfpm_free(e);
  }
  assert(constructor_failures >= 9);
  for (long fault = 0; fault < 24; fault++) {
    bishfpm_t *e = create(&c, dynamic, 16);
    assert(e);
    calls = 0;
    fail_at = fault;
    int result = bishfpm_add_event(e, "g", 1000, ab, 2, NULL, NULL);
    fail_at = -1;
    if (result < 0) {
      event_failures++;
      assert(bishfpm_group_rate(e, "g", 1000) == 0);
      bishfpm_stats_t s;
      bishfpm_get_stats(e, &s);
      assert(s.active_groups == 0);
      assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
      check_count(e, patterns[0], 0, 1);
    } else {
      assert(result >= 0);
      check_count(e, patterns[0], 1000, 1);
    }
    accounting(e);
    bishfpm_free(e);
  }
  assert(event_failures >= 9);
  /* existing group: prepare succeeds, then preflight cancels */
  bishfpm_t *e = create(&c, dynamic, 16);
  assert(e);
  assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
  assert(bishfpm_add_event(e, "g", 2000, abc, 3, NULL, NULL) == -1);
  check_count(e, patterns[0], 0, 1);
  assert(bishfpm_group_rate(e, "g", 0) == 1);
  bishfpm_store_snapshot_t snap;
  assert(bishfpm_get_store_snapshot(e, "g", sizeof(snap), &snap));
  assert(snap.diagnostic[0] == 2 && snap.diagnostic[1] == 1 &&
         snap.diagnostic[2] == 1 && snap.diagnostic[3] == 1);
  assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
  check_count(e, patterns[0], 0, 2);
  accounting(e);
  bishfpm_free(e);
}
static void capacity_and_empty(int dynamic) {
  bishfpm_config_t c = config();
  bishfpm_t *e = create(&c, dynamic, 1);
  assert(e);
  assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
  assert(bishfpm_add_event(e, "g", 2000, abc, 3, NULL, NULL) == -1);
  assert(bishfpm_item_rate(e, "g", "c", 0) == 0);
  check_count(e, patterns[0], 0, 1);
  assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
  check_count(e, patterns[0], 0, 2);
  bishfpm_pattern_pressure_t pressure;
  assert(!bishfpm_get_pattern_pressure(e, "g", &pressure));
  assert(bishfpm_prune(e, 1000, .01) == 0);
  check_count(e, patterns[0], 1000, 1);
  assert(bishfpm_prune(e, 100000, 1) == 1);
  assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
  check_count(e, patterns[0], 0, 1);
  accounting(e);
  bishfpm_free(e);
  /* gate-empty event still commits and finishes its token */
  c.max_itemset_order = 3;
  e = create(&c, dynamic, 4);
  assert(e);
  assert(bishfpm_add_event(e, "g", 2000000, ab, 2, NULL, NULL) == 1);
  assert(bishfpm_add_event(e, "g", 0, abc, 3, NULL, NULL) >= 0);
  check_count(e, patterns[0], 2000000, 1);
  check_count(e, patterns[1], 2000000, 0);
  bishfpm_free(e);
  c.item_rate_threshold = c.min_pattern_rate = 100;
  e = create(&c, dynamic, 4);
  assert(e);
  assert(bishfpm_add_event(e, "g", 0, abc, 3, NULL, NULL) == 0);
  bishfpm_store_snapshot_t snap;
  assert(bishfpm_get_store_snapshot(e, "g", sizeof(snap), &snap));
  assert(!snap.resident_patterns && snap.diagnostic[0] == 1 &&
         snap.diagnostic[2] == 1 && snap.diagnostic[3] == 1);
  bishfpm_free(e);
  /* full store containing raw {a,b,c} accepts repeats of resident {a,b,c},
   * but rejects when stage-1 filtering reduces it to absent subset {a,b} */
  c = config();
  c.min_itemset_order = 2;
  c.max_itemset_order = 3;
  c.item_rate_threshold = 5;
  e = create(&c, dynamic, 1);
  assert(e);
  assert(bishfpm_add_event_weighted(e, "g", 0, abc, 3, 5, NULL, NULL) == 1);
  /* repeat of resident 3-item pattern must succeed at capacity 1 */
  assert(bishfpm_add_event_weighted(e, "g", 0, abc, 3, 1, NULL, NULL) == 1);
  check_count(e, "a\037b\037c", 0, 6);
  const char *only_a[] = {"a"}, *only_b[] = {"b"};
  assert(bishfpm_add_event_weighted(e, "g", 1000, only_a, 1, 10, NULL, NULL) ==
         0);
  assert(bishfpm_add_event_weighted(e, "g", 1000, only_b, 1, 10, NULL, NULL) ==
         0);
  assert(bishfpm_add_event(e, "g", 1000, abc, 3, NULL, NULL) == -1);
  check_count(e, "a\037b\037c", 1000, 3);
  check_count(e, "a\037b", 1000, 0);
  accounting(e);
  bishfpm_free(e);

  /* full capacity=2 store with intersections enabled accepts repeats when both
   * E and E ∩ R are already resident, and rejects absent patterns */
  c = config();
  c.min_itemset_order = 2;
  c.max_itemset_order = 3;
  c.intersection_capacity = 8;
  c.max_intersections_per_event = 4;
  c.closure_ratio = 0;
  e = create(&c, dynamic, 2);
  assert(e);
  assert(bishfpm_add_event(e, "g", 0, abc, 3, NULL, NULL) == 1);
  assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
  assert(bishfpm_add_event(e, "g", 0, abc, 3, NULL, NULL) == 2);
  check_count(e, "a\037b\037c", 0, 2);
  check_count(e, "a\037b", 0, 2);
  const char *abd[] = {"a", "b", "d"};
  assert(bishfpm_add_event(e, "g", 0, abd, 3, NULL, NULL) == -1);
  check_count(e, "a\037b\037c", 0, 2);
  check_count(e, "a\037b", 0, 2);
  accounting(e);
  bishfpm_free(e);

  /* when max_intersections=1 selects a higher-ranked resident intersection
   * (a,b) over an absent lower-ranked one (a,d), exact_store reserves only
   * the single slot needed for the new root pattern */
  c = config();
  c.min_itemset_order = 2;
  c.max_itemset_order = 4;
  c.intersection_capacity = 8;
  c.max_intersections_per_event = 1;
  c.closure_ratio = 0;
  e = create(&c, dynamic, 4);
  assert(e);
  const char *ade[] = {"a", "d", "e"};
  const char *abdf[] = {"a", "b", "d", "f"};
  assert(bishfpm_add_event_weighted(e, "g", 0, abc, 3, 10, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e, "g", 0, ade, 3, 1, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e, "g", 0, ab, 2, 10, NULL, NULL) == 1);
  /* 3/4 slots used; host selects resident a\037b (rate 10 > 1), so abdf fits */
  assert(bishfpm_add_event(e, "g", 0, abdf, 4, NULL, NULL) == 2);
  check_count(e, "a\037b\037d\037f", 0, 1);
  check_count(e, "a\037b", 0, 11);
  check_count(e, "a\037d", 0, 0);
  accounting(e);
  bishfpm_free(e);

  /* even when resident count > intersection_capacity, exact_store plans from
   * the host-selected candidate list without over- or under-reserving */
  c = config();
  c.min_itemset_order = 2;
  c.max_itemset_order = 4;
  c.intersection_capacity = 2;
  c.max_intersections_per_event = 1;
  c.closure_ratio = 0;
  e = create(&c, dynamic, 4);
  assert(e);
  assert(bishfpm_add_event_weighted(e, "g", 0, abc, 3, 10, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e, "g", 0, ab, 2, 10, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e, "g", 0, ade, 3, 1, NULL, NULL) == 1);
  assert(bishfpm_add_event(e, "g", 0, abdf, 4, NULL, NULL) == 2);
  check_count(e, "a\037b\037d\037f", 0, 1);
  accounting(e);
  bishfpm_free(e);
}
static void underflow_decay(int dynamic) {
  bishfpm_config_t c = config();
  c.ewma_half_life_ms = 1;
  c.min_lift = 0;
  bishfpm_t *e = create(&c, dynamic, 1);
  assert(e);
  assert(bishfpm_add_event_weighted(e, "g", 0, ab, 2, UINT32_MAX, NULL, NULL) >=
         0);
  /* 2^-1080 underflows in double, but the scaled count survives; exact
   * comparisons catch any false certified zero */
  double expected = ldexp((double)UINT32_MAX, -1080);
  assert(expected > 0 && expected < DBL_MIN);
  bishfpm_count_bounds_t b;
  assert(bishfpm_pattern_bounds(e, "g", patterns[0], 1080, &b));
  assert(b.known && b.resident && b.lower == expected && b.upper == expected);
  assert(bishfpm_pattern_rate(e, "g", patterns[0], 1080) == expected);
  /* advance group clock first so late update adds to preserved subnormal */
  assert(bishfpm_add_event(e, "g", 1080, ab, 1, NULL, NULL) == 0);
  assert(bishfpm_add_event_weighted(e, "g", 0, ab, 2, UINT32_MAX, NULL, NULL) >=
         0);
  assert(bishfpm_pattern_bounds(e, "g", patterns[0], 1080, &b));
  assert(b.known && b.resident && b.lower == 2 * expected &&
         b.upper == 2 * expected);
  assert(bishfpm_pattern_rate(e, "g", patterns[0], 1080) == 2 * expected);
  bishfpm_free(e);
}
static int unbounded_plan(const bishfpm_config_t *c, const void *raw, size_t n,
                          bishfpm_store_plan_t *out) {
  if (!exact_text_store.plan(c, raw, n, out))
    return 0;
  out->engine_peak_bytes = out->group_peak_bytes = SIZE_MAX;
  return 1;
}
static bishfpm_store_count_t uncertified(void *state, const char *key, size_t n,
                                         uint64_t hash, double weight,
                                         uint64_t now) {
  bishfpm_store_count_t r =
      exact_text_store.update_text(state, key, n, hash, weight, now);
  r.known = 0;
  return r;
}
static void budget_caps(void) {
  bishfpm_config_t c = config();
  unsigned denied = 0, accepted = 0;
  for (size_t limit = 8192; limit <= (2U << 20); limit += 16384) {
    c.max_memory_bytes = limit;
    bishfpm_t *e = create(&c, 1, 16);
    if (!e)
      continue;
    int result = bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL);
    if (result < 0) {
      denied++;
      assert(bishfpm_group_rate(e, "g", 0) == 0);
      bishfpm_stats_t s;
      bishfpm_get_stats(e, &s);
      assert(s.active_groups == 0);
    } else {
      accepted++;
      assert(result == 1);
      /* maintenance must remain possible when replacement allocation is denied
       */
      assert(bishfpm_prune(e, 1000000, 1) == 1);
    }
    accounting(e);
    bishfpm_free(e);
  }
  assert(denied && accepted);
}
static void descriptors(void) {
  bishfpm_config_t c = config();
  exact_store_options_t raw = {4, BISHFPM_STORE_TEXT, "name"};
  bishfpm_store_engine_options_t o;
  bishfpm_store_engine_options_default(&o);
  for (unsigned i = 0; i < 11; i++) {
    bishfpm_store_descriptor_t d = exact_text_store;
    switch (i) {
    case 0:
      d.abi_version++;
      break;
    case 1:
      d.struct_size = offsetof(bishfpm_store_descriptor_t, snapshot);
      break;
    case 2:
      d.capabilities = 0;
      break;
    case 3:
      d.capabilities |= UINT64_C(1) << 63;
      break;
    case 4:
      d.reserved[0] = 1;
      break;
    case 5:
      d.prepare_event = NULL;
      break;
    case 6:
      d.cancel_event = NULL;
      break;
    case 7:
      d.clone_config = NULL;
      break;
    case 8:
      d.query_text = NULL;
      break;
    case 9:
      d.representation = 3;
      break;
    case 10:
      d.reserved0 = 1;
      break;
    }
    assert(!bishfpm_create_with_store(&c, &o, &d, &raw, sizeof(raw)));
  }
  struct {
    uint32_t version, size;
  } short_d = {BISHFPM_STORE_ABI_V2, sizeof(short_d)};
  assert(!bishfpm_create_with_store(
      &c, &o, (const bishfpm_store_descriptor_t *)&short_d, &raw, sizeof(raw)));
  bishfpm_store_descriptor_t v1_old = exact_text_store;
  v1_old.abi_version = 1U;
  assert(!bishfpm_create_with_store(&c, &o, &v1_old, &raw, sizeof(raw)));
  o.struct_size = 8;
  assert(
      !bishfpm_create_with_store(&c, &o, &exact_text_store, &raw, sizeof(raw)));
  bishfpm_store_engine_options_default(&o);
  o.reserved[0] = 1;
  assert(
      !bishfpm_create_with_store(&c, &o, &exact_text_store, &raw, sizeof(raw)));
  o.reserved[0] = 0;
  bishfpm_store_descriptor_t unusual = exact_text_store;
  unusual.plan = unbounded_plan;
  assert(!bishfpm_create_with_store(&c, &o, &unusual, &raw, sizeof(raw)));
  o.memory_mode = BISHFPM_MEMORY_DYNAMIC;
  bishfpm_t *unbounded =
      bishfpm_create_with_store(&c, &o, &unusual, &raw, sizeof(raw));
  assert(unbounded);
  bishfpm_free(unbounded);
  o.memory_mode = BISHFPM_MEMORY_CONSERVATIVE;
  unusual = exact_text_store;
  unusual.update_text = uncertified;
  bishfpm_t *invalid_bounds =
      bishfpm_create_with_store(&c, &o, &unusual, &raw, sizeof(raw));
  assert(invalid_bounds);
  assert(bishfpm_add_event(invalid_bounds, "g", 0, ab, 2, NULL, NULL) == 0);
  bishfpm_free(invalid_bounds);
  /* mandatory v2 prefix is valid */
  union {
    max_align_t align;
    unsigned char data[BISHFPM_STORE_DESCRIPTOR_V2_SIZE];
  } prefix;
  bishfpm_store_descriptor_t short_valid = exact_text_store;
  short_valid.struct_size = sizeof(prefix.data);
  memcpy(prefix.data, &short_valid, sizeof(prefix.data));
  bishfpm_t *prefix_engine = bishfpm_create_with_store(
      &c, &o, (const bishfpm_store_descriptor_t *)prefix.data, &raw,
      sizeof(raw));
  assert(prefix_engine);
  bishfpm_free(prefix_engine);
  struct {
    bishfpm_store_descriptor_t d;
    uint64_t tail;
  } large;
  large.d = exact_text_store;
  large.d.struct_size = sizeof(large);
  large.tail = UINT64_MAX;
  char *name = malloc(32);
  assert(name);
  strcpy(name, "temporary pointer");
  raw.name = name;
  bishfpm_t *e = bishfpm_create_with_store(&c, &o, &large.d, &raw, sizeof(raw));
  assert(e);
  memset(&large, 0, sizeof(large));
  memset(name, 0, 32);
  free(name);
  memset(&raw, 0, sizeof(raw));
  assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 1);
  struct {
    bishfpm_store_description_t d;
    uint64_t tail;
  } desc = {0};
  desc.d.abi_version = BISHFPM_STORE_ABI_V2;
  desc.d.struct_size = sizeof(desc);
  desc.tail = UINT64_MAX;
  assert(bishfpm_get_store_description(e, &desc.d));
  assert(desc.tail == UINT64_MAX);
  assert(desc.d.representation == BISHFPM_STORE_TEXT &&
         desc.d.plan.group_peak_bytes);
  accounting(e);
  bishfpm_free(e);
}

/* independent long-double decayed oracle; callbacks observe each intermediate
 * candidate, including candidates later in the same event */
static struct {
  bishfpm_t *engine;
  long double counts[64], weight;
  unsigned candidates[64], next, count;
  uint64_t now;
} oracle;
static void serialize(unsigned mask, char *out) {
  size_t length = 0;
  for (unsigned i = 0; i < 6; i++)
    if (mask & (1U << i)) {
      if (length)
        out[length++] = '\037';
      out[length++] = 'a' + i;
    }
  out[length] = 0;
}
static void oracle_callback(const char *group, const bishfpm_trigger_t *t,
                            void *ctx) {
  (void)ctx;
  assert(strcmp(group, "g") == 0);
  assert(oracle.next < oracle.count);
  unsigned mask = oracle.candidates[oracle.next++];
  oracle.counts[mask] += oracle.weight;
  char text[16];
  serialize(mask, text);
  assert(strcmp(t->pattern, text) == 0);
  close_to(t->pattern_rate, oracle.counts[mask]);
  for (unsigned i = 0; i < oracle.count; i++) {
    serialize(oracle.candidates[i], text);
    check_count(oracle.engine, text, oracle.now,
                oracle.counts[oracle.candidates[i]]);
  }
}
static void oracle_test(int dynamic) {
  bishfpm_config_t c = config();
  c.max_itemset_order = 6;
  memset(&oracle, 0, sizeof(oracle));
  oracle.engine = create(&c, dynamic, 64);
  assert(oracle.engine);
  uint64_t last = 0;
  for (unsigned e = 0; e < 200; e++) {
    unsigned event_mask = (e * 37 % 63) + 1;
    const char *items[6];
    size_t count = 0;
    for (unsigned i = 0; i < 6; i++)
      if (event_mask & (1U << i))
        items[count++] = keys[i];
    if (count < 2)
      continue;
    uint64_t stamp = e * 31;
    if (e % 7 == 0 && stamp >= 101)
      stamp -= 101;
    oracle.now = stamp > last ? stamp : last;
    long double decay = exp2l(-(long double)(oracle.now - last) / 1000);
    for (unsigned i = 0; i < 64; i++)
      oracle.counts[i] *= decay;
    oracle.weight =
        (1 + e % 13) * exp2l(-(long double)(oracle.now - stamp) / 1000);
    oracle.count = oracle.next = 0;
    oracle.candidates[oracle.count++] = event_mask;
    assert(bishfpm_add_event_weighted(oracle.engine, "g", stamp, items, count,
                                      1 + e % 13, oracle_callback,
                                      NULL) == (int)oracle.count);
    assert(oracle.next == oracle.count);
    last = oracle.now;
    char text[16];
    for (unsigned i = 1; i < 64; i++) {
      serialize(i, text);
      unsigned bits = 0;
      for (unsigned m = i; m; m >>= 1)
        bits += m & 1;
      if (bits < 2 || bits > c.max_itemset_order)
        continue;
      check_count(oracle.engine, text, last + 1000, oracle.counts[i] / 2);
      check_count(oracle.engine, text, 0, oracle.counts[i]);
    }
  }
  accounting(oracle.engine);
  bishfpm_free(oracle.engine);
}
/* Synthetic results exercise the host policy independently of either sketch. */
static bishfpm_store_count_t sample;
static bool subset_evidence;
static bishfpm_store_count_t sample_update(void *s, const char *key, size_t n,
                                           uint64_t h, double w, uint64_t t) {
  (void)s;
  (void)key;
  (void)n;
  (void)h;
  (void)w;
  (void)t;
  return sample;
}
static bishfpm_store_count_t sample_query(const void *s, const char *key,
                                          size_t n, uint64_t h, uint64_t t) {
  (void)s;
  (void)key;
  (void)n;
  (void)h;
  (void)t;
  bishfpm_store_count_t r = sample;
  if (subset_evidence)
    r.lower = 2;
  return r;
}
static double callback_rate;
static void evidence_alert(const char *group, const bishfpm_trigger_t *t,
                           void *ctx) {
  (void)group;
  (*(unsigned *)ctx)++;
  callback_rate = t->pattern_rate;
  assert(isinf(t->pattern_upper_bound) && isinf(t->pattern_error));
}
static void evidence_policy(void) {
  bishfpm_config_t c = config();
  c.min_pattern_rate = 5;
  exact_store_options_t raw = {4, BISHFPM_STORE_TEXT, "name"};
  bishfpm_store_descriptor_t d = exact_text_store;
  d.capabilities = BISHFPM_STORE_ALERT_EVIDENCE | BISHFPM_STORE_RESIDENT_BOUNDS;
  assert(!bishfpm_create_with_store(&c, NULL, &d, &raw, sizeof(raw)));
  d.capabilities =
      BISHFPM_STORE_ALERT_EVIDENCE | BISHFPM_STORE_HEURISTIC_ESTIMATES;
  d.update_text = sample_update;
  d.query_text = sample_query;
  /* A large parent estimate must not suppress a child with more evidence. */
  c.max_itemset_order = 3;
  c.subsumption_ratio = 1;
  c.trigger_cooldown_ms = 100;
  sample = (bishfpm_store_count_t){5, 99, 1, 0, BISHFPM_UPDATE_RESIDENT, 0};
  subset_evidence = true;
  bishfpm_t *subset_engine =
      bishfpm_create_with_store(&c, NULL, &d, &raw, sizeof(raw));
  assert(subset_engine);
  assert(bishfpm_add_event(subset_engine, "g", 0, ab, 2, NULL, NULL) == 1);
  assert(bishfpm_add_event(subset_engine, "g", 0, abc, 3, NULL, NULL) == 1);
  bishfpm_free(subset_engine);
  subset_evidence = false;
  c = config();
  c.min_pattern_rate = 5;
  for (unsigned legacy = 0; legacy < 2; legacy++) {
    if (legacy)
      d.capabilities = BISHFPM_STORE_HEURISTIC_ESTIMATES;
    bishfpm_t *e = bishfpm_create_with_store(&c, NULL, &d, &raw, sizeof(raw));
    assert(e);
    unsigned alerts = 0;
    sample = (bishfpm_store_count_t){legacy ? 0 : 4,          99, 1, 0,
                                     BISHFPM_UPDATE_RESIDENT, 0};
    assert(bishfpm_add_event(e, "g", 0, ab, 2, evidence_alert, &alerts) ==
           (legacy ? 1 : 0));
    assert(alerts == legacy);
    assert(bishfpm_pattern_rate(e, "g", "a\037b", 0) == 99);
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(e, "g", "a\037b", 0, &b));
    assert(!b.known && b.resident && b.lower == 0 && isinf(b.upper));
    if (legacy)
      assert(callback_rate == 99);
    else {
      sample.lower = 5;
      assert(bishfpm_add_event(e, "g", 0, ab, 2, evidence_alert, &alerts) == 1);
      assert(callback_rate == 5 && alerts == 1);
    }
    const bishfpm_store_count_t invalid[] = {
        {NAN, 99, 1, 0, BISHFPM_UPDATE_RESIDENT, 0},
        {INFINITY, 99, 1, 0, BISHFPM_UPDATE_RESIDENT, 0},
        {-1, 99, 1, 0, BISHFPM_UPDATE_RESIDENT, 0},
        {5, NAN, 1, 0, BISHFPM_UPDATE_RESIDENT, 0},
        {5, 99, 0, 0, BISHFPM_UPDATE_FILTERED, 0},
        {5, 99, 1, 1, BISHFPM_UPDATE_RESIDENT, 0},
        {5, 99, 1, 0, BISHFPM_UPDATE_RESIDENT, 1}};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
      sample = invalid[i];
      assert(bishfpm_add_event(e, "g", 0, ab, 2, evidence_alert, &alerts) == 0);
    }
    if (legacy) {
      sample = (bishfpm_store_count_t){5, 99, 1, 0, BISHFPM_UPDATE_RESIDENT, 0};
      assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) == 0);
    }
    bishfpm_free(e);
  }
}
int main(void) {
  evidence_policy();
  descriptors();
  budget_caps();
  for (int dynamic = 0; dynamic < 2; dynamic++) {
    failures(dynamic);
    capacity_and_empty(dynamic);
    underflow_decay(dynamic);
    oracle_test(dynamic);
  }
  puts("test_store_plugin passed.");
}
