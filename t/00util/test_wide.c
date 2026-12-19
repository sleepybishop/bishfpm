/* wide coalescing architecture tests across all five text backends */
#include "bishfpm.h"
#include "bishfpm_heavykeeper.h"
#include "bishfpm_lowlevel.h"
#include "bishfpm_uss.h"
#include "bishfpm_wavingsketch.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
  BACKEND_SS = 0,
  BACKEND_FSS = 1,
  BACKEND_HK = 2,
  BACKEND_USS = 3,
  BACKEND_WS = 4,
  BACKEND_COUNT = 5
} backend_kind_t;

static bishfpm_t *create_backend(backend_kind_t kind, const bishfpm_config_t *c,
                                 bishfpm_memory_mode_t mode) {
  if (kind == BACKEND_SS || kind == BACKEND_FSS) {
    bishfpm_options_t o;
    bishfpm_options_default(&o);
    o.store = kind == BACKEND_FSS ? BISHFPM_STORE_FSS : BISHFPM_STORE_SS;
    o.sketch_width = kind == BACKEND_FSS ? c->topk_k * 4 : 0;
    o.memory_mode = mode;
    return bishfpm_create_with_options(c, &o);
  }
  bishfpm_store_engine_options_t so;
  bishfpm_store_engine_options_default(&so);
  so.memory_mode = mode;
  so.notification_capacity = c->topk_k;
  if (kind == BACKEND_HK) {
    bishfpm_heavykeeper_options_t hk;
    bishfpm_heavykeeper_options_default(&hk);
    hk.capacity = c->topk_k;
    hk.width = c->topk_k * 4;
    return bishfpm_create_with_store(c, &so, &bishfpm_heavykeeper_store, &hk,
                                     sizeof(hk));
  }
  if (kind == BACKEND_USS) {
    bishfpm_uss_options_t uss;
    bishfpm_uss_options_default(&uss);
    uss.capacity = c->topk_k;
    uss.random_seed = 42;
    return bishfpm_create_with_store(c, &so, &bishfpm_uss_store, &uss,
                                     sizeof(uss));
  }
  bishfpm_wavingsketch_options_t ws;
  bishfpm_wavingsketch_options_default(&ws);
  ws.cells_per_bucket = 4;
  ws.buckets = c->topk_k >= 4 ? c->topk_k / 4 : 1;
  return bishfpm_create_with_store(c, &so, &bishfpm_wavingsketch_store, &ws,
                                   sizeof(ws));
}

typedef struct {
  int total;
  int exact_match;
  int leaked_steady;
  int leaked_noise;
  uint32_t max_order;
  const char *expected;
  double last_exact_rate;
  double last_store_rate;
  double last_inherited;
  double last_exact_upper;
  double last_exact_error;
  bishfpm_t *check_bounds;
} capture_t;

static void capture_cb(const char *grp, const bishfpm_trigger_t *t, void *ud) {
  capture_t *cap = ud;
  if (cap->check_bounds) {
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(cap->check_bounds, grp, t->pattern,
                                  t->timestamp, &b));
    assert(b.known && b.resident && t->pattern_rate == b.lower);
    assert(t->pattern_upper_bound == b.upper);
    assert(t->pattern_error == b.upper - b.lower);
  }
  cap->total++;
  if (t->item_count > cap->max_order)
    cap->max_order = t->item_count;
  if (cap->expected && strcmp(t->pattern, cap->expected) == 0) {
    cap->exact_match++;
    cap->last_exact_rate = t->effective_pattern_rate;
    cap->last_store_rate = t->pattern_rate;
    cap->last_inherited = t->inherited_lower_bound;
    assert(fabs(t->effective_pattern_rate - t->pattern_rate -
                t->inherited_lower_bound) < 1e-6);
    assert(fabs(t->rate_fraction - t->effective_pattern_rate / t->group_rate) <
           1e-6);
    cap->last_exact_upper = t->pattern_upper_bound;
    cap->last_exact_error = t->pattern_error;
  }
  if (strstr(t->pattern, "f00=prod") || strstr(t->pattern, "f01=us-east") ||
      strstr(t->pattern, "f02=POST") || strstr(t->pattern, "f03=v2"))
    cap->leaked_steady++;
  if (strstr(t->pattern, "noise_"))
    cap->leaked_noise++;
}

/* 36-field events with a 9-item burst and 23 unique noise fields */
static void test_36_field_all_backends(void) {
  char expected[512];
  size_t pos = 0;
  for (int i = 4; i <= 12; i++) {
    if (pos)
      expected[pos++] = BISHFPM_ITEM_DELIM;
    pos += (size_t)snprintf(expected + pos, sizeof(expected) - pos,
                            "f%02d=burst", i);
  }
  expected[pos] = '\0';

  for (int b = 0; b < BACKEND_COUNT; b++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.item_surge_ratio = 2.0;
    c.surge_mode = BISHFPM_SURGE_SHARE;
    c.item_rate_threshold = 2.0;
    c.item_share_threshold = 0.05;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.05;
    c.min_itemset_order = 2;
    c.max_itemset_order = 128;
    c.topk_k = 64;
    c.max_facets_per_group = 64;
    c.facet_capacity = 32;
    c.trigger_cooldown_ms = 60000;
    c.hash_seed = 0x12345678ULL;

    bishfpm_t *e =
        create_backend((backend_kind_t)b, &c, BISHFPM_MEMORY_CONSERVATIVE);
    assert(e != NULL);

    capture_t cap = {0};
    cap.expected = expected;
    char buf[36][48];
    const char *items[36];
    uint64_t rng = 777;

    /* baseline phase: 4 steady, 9 varied, 23 unique noise fields */
    for (int step = 0; step < 400; step++) {
      uint64_t ts = (uint64_t)step * 300;
      snprintf(buf[0], sizeof(buf[0]), "f00=prod");
      snprintf(buf[1], sizeof(buf[1]), "f01=us-east");
      snprintf(buf[2], sizeof(buf[2]), "f02=POST");
      snprintf(buf[3], sizeof(buf[3]), "f03=v2");
      for (int f = 4; f <= 12; f++) {
        uint64_t r = bishfpm_splitmix64(&rng) % 20;
        snprintf(buf[f], sizeof(buf[f]), "f%02d=bg%02llu", f,
                 (unsigned long long)r);
      }
      for (int f = 13; f < 36; f++) {
        snprintf(buf[f], sizeof(buf[f]), "f%02d=noise_%d_%d", f, step, f);
      }
      for (int f = 0; f < 36; f++)
        items[f] = buf[f];
      int rc = bishfpm_add_event(e, "svc", ts, items, 36, capture_cb, &cap);
      assert(rc >= 0);
    }

    /* burst phase: 9 fields lock onto coordinated anomaly */
    for (int step = 0; step < 120; step++) {
      uint64_t ts = 120000 + (uint64_t)step * 100;
      snprintf(buf[0], sizeof(buf[0]), "f00=prod");
      snprintf(buf[1], sizeof(buf[1]), "f01=us-east");
      snprintf(buf[2], sizeof(buf[2]), "f02=POST");
      snprintf(buf[3], sizeof(buf[3]), "f03=v2");
      for (int f = 4; f <= 12; f++)
        snprintf(buf[f], sizeof(buf[f]), "f%02d=burst", f);
      for (int f = 13; f < 36; f++)
        snprintf(buf[f], sizeof(buf[f]), "f%02d=noise_b_%d_%d", f, step, f);
      for (int f = 0; f < 36; f++)
        items[f] = buf[f];
      int rc = bishfpm_add_event(e, "svc", ts, items, 36, capture_cb, &cap);
      assert(rc >= 0);
    }

    bishfpm_stats_t st;
    bishfpm_get_stats(e, &st);
    assert(st.events_rejected == 0);
    assert(cap.exact_match >= 1);
    assert(cap.leaked_steady == 0);
    assert(cap.leaked_noise == 0);
    bishfpm_free(e);
  }
}

/* prefix overflow drops unseen prefixes cleanly; delimiter 0 shares facet 0 */
static void test_facet_partitioning_and_overflow(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.max_facets_per_group = 4; /* facet 0 + 3 prefixed facets */
  c.facet_capacity = 8;
  c.item_rate_threshold = 0.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.min_pattern_rate = 0.0;
  c.promotion_fraction = 0.0;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);

  const char *ev[] = {"p0=a", "p1=b", "p2=c", "p3=d", "p4=e", "raw_tag"};
  assert(bishfpm_add_event(e, "g", 1000, ev, 6, NULL, NULL) >= 0);
  bishfpm_stats_t st;
  bishfpm_get_stats(e, &st);
  assert(st.events_rejected == 0);
  assert(bishfpm_item_rate(e, "g", "p0=a", 1000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "p1=b", 1000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "p2=c", 1000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "raw_tag", 1000) == 1.0);
  /* overflow prefixes must be dropped without polluting facet 0 */
  assert(bishfpm_item_rate(e, "g", "p3=d", 1000) == 0.0);
  assert(bishfpm_item_rate(e, "g", "p4=e", 1000) == 0.0);
  bishfpm_free(e);

  /* delimiter '\0' disables prefix partitioning and routes all to facet 0 */
  c.facet_delimiter = '\0';
  c.max_facets_per_group = 1;
  c.facet_capacity = 16;
  e = bishfpm_create(&c);
  assert(e != NULL);
  assert(bishfpm_add_event(e, "g", 1000, ev, 6, NULL, NULL) >= 0);
  for (size_t i = 0; i < 6; i++)
    assert(bishfpm_item_rate(e, "g", ev[i], 1000) == 1.0);
  bishfpm_free(e);
}

/* share surge vs debiased velocity surge vs static fallback */
static void test_surge_modes(void) {
  /* 1. share surge excludes steady 100% tag even during a 10x volume spike */
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 5000.0;
  c.baseline_half_life_ms = 60000.0;
  c.item_surge_ratio = 2.0;
  c.surge_mode = BISHFPM_SURGE_SHARE;
  c.item_rate_threshold = 2.0;
  c.min_pattern_rate = 5.0;
  c.promotion_fraction = 0.05;
  c.trigger_cooldown_ms = 60000;

  bishfpm_t *share_eng = bishfpm_create(&c);
  assert(share_eng != NULL);
  capture_t cap = {0};
  cap.expected = "asn=bad\037path=/login\037ua=bot";

  /* steady baseline: 1 event/sec for 120s */
  for (int i = 0; i < 120; i++) {
    char pbuf[32];
    snprintf(pbuf, sizeof(pbuf), "path=/p%d", i % 10);
    const char *bg[] = {"f00=prod", pbuf, "asn=good", "ua=browser"};
    assert(bishfpm_add_event(share_eng, "g", (uint64_t)i * 1000, bg, 4,
                             capture_cb, &cap) >= 0);
  }
  assert(cap.total == 0);

  /* 10x attack spike: f00=prod stays on 100% of events, attackers appear */
  for (int i = 0; i < 100; i++) {
    uint64_t ts = 120000 + (uint64_t)i * 100;
    const char *atk[] = {"f00=prod", "asn=bad", "path=/login", "ua=bot"};
    assert(bishfpm_add_event(share_eng, "g", ts, atk, 4, capture_cb, &cap) >=
           0);
  }
  assert(cap.exact_match >= 1);
  assert(cap.leaked_steady == 0);
  bishfpm_free(share_eng);

  /* 2. velocity surge detects pure volume spike and stays silent at t=0 */
  c.surge_mode = BISHFPM_SURGE_VELOCITY;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 0.0;
  c.promotion_fraction = 0.0;
  bishfpm_t *vel_eng = bishfpm_create(&c);
  assert(vel_eng != NULL);
  const char *same[] = {"env=prod", "path=/api"};
  /* at t=0 cold-start bias correction keeps surge == 1.0 (< 2.0) */
  assert(bishfpm_add_event(vel_eng, "g", 0, same, 2, NULL, NULL) == 0);
  bishfpm_free(vel_eng);

  c.item_rate_threshold = 2.0;
  c.min_pattern_rate = 5.0;
  c.promotion_fraction = 0.1;
  vel_eng = bishfpm_create(&c);
  bishfpm_config_t cs = c;
  cs.surge_mode = BISHFPM_SURGE_SHARE;
  bishfpm_t *sh_eng = bishfpm_create(&cs);
  assert(vel_eng && sh_eng);
  int vel_alerts = 0, sh_alerts = 0;
  /* steady 1 event/sec for 120s */
  for (int i = 0; i < 120; i++) {
    vel_alerts += bishfpm_add_event(vel_eng, "g", (uint64_t)i * 1000, same, 2,
                                    NULL, NULL);
    sh_alerts +=
        bishfpm_add_event(sh_eng, "g", (uint64_t)i * 1000, same, 2, NULL, NULL);
  }
  assert(vel_alerts == 0 && sh_alerts == 0);
  /* pure 10x volume spike on identical fields */
  for (int i = 0; i < 150; i++) {
    uint64_t ts = 120000 + (uint64_t)i * 100;
    vel_alerts += bishfpm_add_event(vel_eng, "g", ts, same, 2, NULL, NULL);
    sh_alerts += bishfpm_add_event(sh_eng, "g", ts, same, 2, NULL, NULL);
  }
  assert(vel_alerts >= 1);
  assert(sh_alerts == 0);
  bishfpm_free(vel_eng);
  bishfpm_free(sh_eng);

  /* 3. static fallback (BISHFPM_SURGE_NONE) fires from t=0 */
  bishfpm_config_default(&c);
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 0.0;
  c.promotion_fraction = 0.0;
  bishfpm_t *stat_eng = bishfpm_create(&c);
  assert(stat_eng != NULL);
  assert(bishfpm_add_event(stat_eng, "g", 0, same, 2, NULL, NULL) == 1);
  bishfpm_free(stat_eng);

  /* 4. share/velocity mode with item_surge_ratio = 0 also disables surge */
  c.surge_mode = BISHFPM_SURGE_SHARE;
  c.item_surge_ratio = 0.0;
  stat_eng = bishfpm_create(&c);
  assert(stat_eng != NULL);
  assert(bishfpm_add_event(stat_eng, "g", 0, same, 2, NULL, NULL) == 1);
  bishfpm_free(stat_eng);
}

/* atomic zero-mutation preflight rejection on elevated overflow */
static void test_atomic_preflight_rejection(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 5.0;
  c.min_pattern_rate = 5.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 2;
  c.max_itemset_order = 8;
  c.max_facets_per_group = 64;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);

  char buf[40][32];
  const char *items[40];
  /* heat 5 items above threshold 5.0 */
  for (int i = 0; i < 5; i++) {
    snprintf(buf[i], sizeof(buf[i]), "f%02d=hot", i);
    items[i] = buf[i];
  }
  assert(bishfpm_add_event_weighted(e, "g", 1000, items, 5, 10, NULL, NULL) >=
         0);

  /* 40-field event with only 5 elevated items must succeed */
  for (int i = 5; i < 40; i++) {
    snprintf(buf[i], sizeof(buf[i]), "f%02d=cold_%d", i, i);
    items[i] = buf[i];
  }
  assert(bishfpm_add_event(e, "g", 1000, items, 40, NULL, NULL) >= 0);

  /* heat 5 more items (total 10 elevated > max_itemset_order = 8) */
  const char *more[5];
  for (int i = 0; i < 5; i++) {
    snprintf(buf[5 + i], sizeof(buf[5 + i]), "f%02d=hot2", 5 + i);
    more[i] = buf[5 + i];
  }
  assert(bishfpm_add_event_weighted(e, "g", 1000, more, 5, 10, NULL, NULL) >=
         0);

  double g_before = bishfpm_group_rate(e, "g", 1000);
  double i_before = bishfpm_item_rate(e, "g", buf[0], 1000);
  /* now 10 items are elevated -> rejected atomically with zero mutation */
  assert(bishfpm_add_event(e, "g", 1000, items, 40, NULL, NULL) == -1);
  assert(bishfpm_group_rate(e, "g", 1000) == g_before);
  assert(bishfpm_item_rate(e, "g", buf[0], 1000) == i_before);
  bishfpm_rejection_stats_t rej;
  bishfpm_get_rejection_stats(e, &rej);
  assert(rej.candidate_limit == 1);
  bishfpm_free(e);

  /* pattern length overflow (> 4096 bytes) rejects atomically */
  bishfpm_config_default(&c);
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 0.0;
  c.promotion_fraction = 0.0;
  c.max_itemset_order = 32;
  e = bishfpm_create(&c);
  assert(e != NULL);
  char long_buf[18][251];
  const char *long_items[18];
  for (int i = 0; i < 18; i++) {
    memset(long_buf[i], 'a' + i, 250);
    long_buf[i][250] = '\0';
    long_items[i] = long_buf[i];
  }
  assert(bishfpm_add_event(e, "g", 1000, long_items, 18, NULL, NULL) == -1);
  assert(bishfpm_group_rate(e, "g", 1000) == 0.0);
  assert(bishfpm_item_rate(e, "g", long_items[0], 1000) == 0.0);
  bishfpm_get_rejection_stats(e, &rej);
  assert(rej.pattern_length_limit == 1);
  bishfpm_free(e);
}

/* CICLAD intersection discovers 9-item core amidst alternating extra items */
static void test_ciclad_intersection_recovery(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 10.0;
  c.promotion_fraction = 0.0;
  c.closure_ratio = 0.90;
  c.trigger_cooldown_ms = 0;
  c.intersection_capacity = 64;
  c.max_intersections_per_event = 16;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);

  const char *core[9] = {"k00=v", "k01=v", "k02=v", "k03=v", "k04=v",
                         "k05=v", "k06=v", "k07=v", "k08=v"};
  char expected[256];
  size_t pos = 0;
  for (int i = 0; i < 9; i++) {
    if (pos)
      expected[pos++] = BISHFPM_ITEM_DELIM;
    pos +=
        (size_t)snprintf(expected + pos, sizeof(expected) - pos, "%s", core[i]);
  }
  expected[pos] = '\0';

  const char *ev_a[10], *ev_b[10], *ev_c[10];
  for (int i = 0; i < 9; i++) {
    ev_a[i] = core[i];
    ev_b[i] = core[i];
    ev_c[i] = core[i];
  }
  ev_a[9] = "x=hot_a";
  ev_b[9] = "x=hot_b";
  ev_c[9] = "x=hot_c";

  capture_t cap = {0};
  cap.expected = expected;
  /* send 30 events rotating 3 extra hot items: core is discovered at step 1
   * and receives exactly 1 update per event (never double-counted despite
   * intersecting multiple residents) */
  for (int step = 0; step < 30; step++) {
    const char **ev = step % 3 == 0 ? ev_a : step % 3 == 1 ? ev_b : ev_c;
    assert(bishfpm_add_event(e, "g", 1000, ev, 10, capture_cb, &cap) >= 0);
  }

  assert(cap.exact_match >= 1);
  bishfpm_count_bounds_t bounds;
  assert(bishfpm_pattern_bounds(e, "g", expected, 1000, &bounds));
  assert(bounds.known && bounds.resident);
  /* discovered on step 1 -> certified evaluated-candidate count is exact 29.0
   * across 30 events (inherited support stays separate from certified bounds)
   */
  assert(fabs(bounds.lower - 29.0) < 1e-6);
  assert(fabs(bounds.upper - 29.0) < 1e-6);
  bishfpm_free(e);
}

/* overlapping simultaneous bursts separate cleanly */
static void test_overlapping_simultaneous_bursts(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 10.0;
  c.promotion_fraction = 0.0;
  c.closure_ratio = 0.90;
  c.trigger_cooldown_ms = 60000;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);

  const char *s1[] = {"a=1", "b=1", "c=1", "d=1", "e=1"};
  const char *s2[] = {"d=1", "e=1", "f=1", "g=1", "h=1"};
  const char *both[] = {"a=1", "b=1", "c=1", "d=1", "e=1", "f=1", "g=1", "h=1"};

  for (int i = 0; i < 20; i++) {
    assert(bishfpm_add_event(e, "g", 1000, s1, 5, NULL, NULL) >= 0);
    assert(bishfpm_add_event(e, "g", 1000, s2, 5, NULL, NULL) >= 0);
    if (i % 4 == 0)
      assert(bishfpm_add_event(e, "g", 1000, both, 8, NULL, NULL) >= 0);
  }

  bishfpm_count_bounds_t b1, b2, bcore;
  assert(bishfpm_pattern_bounds(e, "g", "a=1\037b=1\037c=1\037d=1\037e=1", 1000,
                                &b1));
  assert(bishfpm_pattern_bounds(e, "g", "d=1\037e=1\037f=1\037g=1\037h=1", 1000,
                                &b2));
  assert(bishfpm_pattern_bounds(e, "g", "d=1\037e=1", 1000, &bcore));
  assert(b1.resident && b1.lower >= 20.0);
  assert(b2.resident && b2.lower >= 20.0);
  assert(bcore.resident && bcore.lower >= 40.0);
  bishfpm_free(e);
}

/* closure and subsumption suppression */
static void test_closure_and_subsumption(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 1.0;
  c.promotion_fraction = 0.0;
  c.closure_ratio = 0.90;
  c.subsumption_ratio = 0.0;
  c.trigger_cooldown_ms = 0;

  /* closure: superset E={a,b,c} (rate 10) suppresses intersection I={a,b}
   * (rate 10) because 10 >= 0.90 * 10 */
  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);
  const char *ab[] = {"a=1", "b=1"};
  const char *abc[] = {"a=1", "b=1", "c=1"};
  /* seed ab with weight 1 so it sits in the intersection index */
  assert(bishfpm_add_event(e, "g", 1000, ab, 2, NULL, NULL) == 1);
  /* add abc with weight 10 -> abc has 10, ab has 11: 10 >= 0.90 * 11 (9.9) */
  capture_t cap = {0};
  cap.expected = "a=1\037b=1\037c=1";
  assert(bishfpm_add_event_weighted(e, "g", 1000, abc, 3, 10, capture_cb,
                                    &cap) == 1);
  assert(cap.total == 1 && cap.exact_match == 1);
  bishfpm_free(e);

  /* subsumption: active cooldown on I={a,b} (rate 100) suppresses weak E
   * {a,b,c} (rate 10 < 0.85 * 100) */
  c.subsumption_ratio = 0.85;
  c.trigger_cooldown_ms = 60000;
  e = bishfpm_create(&c);
  assert(e != NULL);
  assert(bishfpm_add_event_weighted(e, "g", 1000, ab, 2, 100, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e, "g", 1000, abc, 3, 10, NULL, NULL) == 0);
  bishfpm_free(e);

  /* invalid: subsumption_ratio > closure_ratio rejected */
  c.closure_ratio = 0.90;
  c.subsumption_ratio = 0.95;
  assert(bishfpm_create(&c) == NULL);
}

/* very wide patterns: 128 items and ~4000 bytes across all 5 text backends */
static void test_very_wide_patterns_all_backends(void) {
  char names128[128][16];
  const char *items128[128];
  for (int i = 0; i < 128; i++) {
    snprintf(names128[i], sizeof(names128[i]), "i%03d", i);
    items128[i] = names128[i];
  }

  char names16[16][250];
  const char *items16[16];
  char expected16[BISHFPM_MAX_PATTERN_LEN];
  size_t pos = 0;
  for (int i = 0; i < 16; i++) {
    memset(names16[i], 'a' + i, 249);
    names16[i][249] = '\0';
    items16[i] = names16[i];
    if (pos)
      expected16[pos++] = BISHFPM_ITEM_DELIM;
    memcpy(expected16 + pos, names16[i], 249);
    pos += 249;
  }
  expected16[pos] = '\0';
  assert(pos == 16 * 249 + 15 && pos < BISHFPM_MAX_PATTERN_LEN);

  for (int b = 0; b < BACKEND_COUNT; b++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 1.0;
    c.promotion_fraction = 0.0;
    c.max_itemset_order = 128;
    c.facet_capacity = 256;
    c.topk_k = 16;

    bishfpm_t *e =
        create_backend((backend_kind_t)b, &c, BISHFPM_MEMORY_DYNAMIC);
    assert(e != NULL);

    /* 128-item pattern */
    capture_t cap128 = {0};
    assert(bishfpm_add_event(e, "g128", 1000, items128, 128, capture_cb,
                             &cap128) == 1);
    assert(cap128.total == 1 && cap128.max_order == 128);

    /* 3999-byte pattern */
    capture_t cap16 = {0};
    cap16.expected = expected16;
    assert(bishfpm_add_event(e, "g4k", 1000, items16, 16, capture_cb, &cap16) ==
           1);
    assert(cap16.exact_match == 1);
    assert(bishfpm_pattern_rate(e, "g4k", expected16, 1000) >= 1.0);

    bishfpm_free(e);
  }
}

/* memory accounting and pruning across conservative and dynamic modes */
static void test_memory_and_pruning(void) {
  for (int m = 0; m < 2; m++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 1000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 0.0;
    c.promotion_fraction = 0.0;
    c.topk_k = 32;
    c.max_groups = 4;

    bishfpm_options_t o;
    bishfpm_options_default(&o);
    o.memory_mode = m ? BISHFPM_MEMORY_DYNAMIC : BISHFPM_MEMORY_CONSERVATIVE;
    bishfpm_t *e = bishfpm_create_with_options(&c, &o);
    assert(e != NULL);

    const char *ev1[] = {"f0=a", "f1=b", "f2=c"};
    const char *ev2[] = {"f0=a", "f1=b", "f3=d"};
    assert(bishfpm_add_event(e, "g1", 1000, ev1, 3, NULL, NULL) >= 0);
    assert(bishfpm_add_event(e, "g1", 1000, ev2, 3, NULL, NULL) >= 0);
    assert(bishfpm_add_event(e, "g2", 1000, ev1, 3, NULL, NULL) >= 0);

    bishfpm_memory_stats_t mem;
    bishfpm_get_memory_stats(e, &mem);
    assert(mem.current_bytes <= mem.limit_bytes);
    if (mem.mode == BISHFPM_MEMORY_DYNAMIC) {
      assert(mem.current_bytes <= mem.peak_bytes);
      assert(mem.peak_bytes <= mem.limit_bytes);
    }

    /* prune stale items/intersections/groups */
    size_t pruned = bishfpm_prune(e, 100000, 0.5);
    assert(pruned == 2);
    bishfpm_stats_t st;
    bishfpm_get_stats(e, &st);
    assert(st.active_groups == 0);
    assert(st.groups_pruned == 2);

    bishfpm_get_memory_stats(e, &mem);
    assert(mem.current_bytes <= mem.limit_bytes);
    if (mem.mode == BISHFPM_MEMORY_DYNAMIC)
      assert(mem.current_bytes <= mem.peak_bytes);
    bishfpm_free(e);
  }
}

/* idle prefixed facets reclaim slots and backing memory during prune */
static void test_facet_prefix_recycling(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 1e100;
  c.max_facets_per_group = 4; /* facet 0 + 3 prefixed facets */
  c.facet_capacity = 4;
  c.max_groups = 1;

  bishfpm_options_t o;
  bishfpm_options_default(&o);
  o.memory_mode = BISHFPM_MEMORY_DYNAMIC;
  bishfpm_t *e = bishfpm_create_with_options(&c, &o);
  assert(e != NULL);

  /* fill all 3 prefixed facets and spill p0 into its FSS sketch */
  const char *phase1[] = {"p0=a", "p1=b", "p2=c", "p3=d"};
  assert(bishfpm_add_event(e, "g", 1000, phase1, 4, NULL, NULL) == 0);
  for (int i = 0; i < 8; i++) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "p0=spill_%d", i);
    const char *it[] = {tmp};
    assert(bishfpm_add_event(e, "g", 1000, it, 1, NULL, NULL) == 0);
  }
  assert(bishfpm_item_rate(e, "g", "p1=b", 1000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "p2=c", 1000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "p3=d", 1000) == 0.0);

  bishfpm_memory_stats_t mem_full;
  bishfpm_get_memory_stats(e, &mem_full);

  /* keep group alive on facet 0 while p0, p1, p2 decay below cutoff */
  const char *hb[] = {"heartbeat"};
  assert(bishfpm_add_event_weighted(e, "g", 50000, hb, 1, 10, NULL, NULL) == 0);
  assert(bishfpm_prune(e, 50000, 0.5) == 0);

  bishfpm_memory_stats_t mem_reclaimed;
  bishfpm_get_memory_stats(e, &mem_reclaimed);
  assert(mem_reclaimed.current_bytes < mem_full.current_bytes);

  /* three new prefixes must now succeed using the reclaimed slots */
  const char *phase2[] = {"p3=x", "p4=y", "p5=z"};
  assert(bishfpm_add_event(e, "g", 50000, phase2, 3, NULL, NULL) == 0);
  assert(bishfpm_item_rate(e, "g", "p3=x", 50000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "p4=y", 50000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "p5=z", 50000) == 1.0);

  /* old prefix p0 now overflows while p3..p5 occupy all 3 slots */
  const char *overflow[] = {"p0=again"};
  assert(bishfpm_add_event(e, "g", 50000, overflow, 1, NULL, NULL) == 0);
  assert(bishfpm_item_rate(e, "g", "p0=again", 50000) == 0.0);

  /* keep p3 alive while p4 and p5 decay; partial reclaim preserves p3 lookup */
  const char *keep[] = {"p3=x"};
  assert(bishfpm_add_event_weighted(e, "g", 100000, keep, 1, 10, NULL, NULL) ==
         0);
  assert(bishfpm_prune(e, 100000, 0.5) == 0);
  assert(bishfpm_item_rate(e, "g", "p3=x", 100000) >= 9.0);

  const char *phase3[] = {"p0=back", "p6=new"};
  assert(bishfpm_add_event(e, "g", 100000, phase3, 2, NULL, NULL) == 0);
  assert(bishfpm_item_rate(e, "g", "p0=back", 100000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "p6=new", 100000) == 1.0);
  assert(bishfpm_item_rate(e, "g", "p3=x", 100000) >= 9.0);
  bishfpm_free(e);
}

/* topk string pool in-place compaction and dynamic growth up to 4 KiB keys */
static void test_topk_pool_compaction_and_growth(void) {
  for (int fss = 0; fss < 2; fss++) {
    bishfpm_topk_t *t = fss ? bishfpm_topk_new_fss(8, 100000.0, 32, 42)
                            : bishfpm_topk_new(8, 100000.0);
    assert(t != NULL);
    size_t initial_bytes = bishfpm_topk_storage_bytes(t);

    /* churn 300 distinct short keys: must compact in place without growing */
    char key[48];
    for (int i = 0; i < 300; i++) {
      snprintf(key, sizeof(key), "churn_key_%04d", i);
      double r = bishfpm_topk_add(t, key, (uint32_t)(i + 1), 1000);
      assert(r >= (double)(i + 1));
    }
    assert(bishfpm_topk_storage_bytes(t) == initial_bytes);
    assert(bishfpm_topk_count(t) == 8);
    assert(bishfpm_topk_query(t, "churn_key_0299", 1000) >= 300.0);

    /* now insert 8 distinct 3999-byte patterns simultaneously */
    bishfpm_topk_reset(t);
    char big[8][BISHFPM_TOPK_MAX_STR];
    for (int i = 0; i < 8; i++) {
      memset(big[i], 'a' + i, BISHFPM_TOPK_MAX_STR - 1);
      big[i][0] = (char)('0' + i);
      big[i][BISHFPM_TOPK_MAX_STR - 1] = '\0';
      assert(bishfpm_topk_add(t, big[i], (uint32_t)(10 + i), 2000) >=
             (double)(10 + i));
    }
    assert(bishfpm_topk_storage_bytes(t) > initial_bytes);
    assert(bishfpm_topk_count(t) == 8);
    for (int i = 0; i < 8; i++)
      assert(fabs(bishfpm_topk_query(t, big[i], 2000) - (10.0 + i)) < 1e-6);

    bishfpm_topk_item_t top[8];
    assert(bishfpm_topk_get_top(t, 2000, top, 8) == 8);
    assert(strcmp(top[0].pattern, big[7]) == 0);
    assert(strcmp(top[7].pattern, big[0]) == 0);

    /* prune half and verify survivors remain intact after compaction */
    assert(bishfpm_topk_prune(t, 2000, 14.0) == 4);
    assert(bishfpm_topk_count(t) == 4);
    for (int i = 4; i < 8; i++)
      assert(fabs(bishfpm_topk_query(t, big[i], 2000) - (10.0 + i)) < 1e-6);
    bishfpm_topk_free(t);
  }
}

/* cooldown string pool growth, expiry compaction, and saturation bound */
static void test_cooldown_pool_compaction_and_saturation(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 0.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 1;
  c.max_itemset_order = 20;
  c.topk_k = 16;
  c.max_groups = 1;
  c.facet_capacity = 512;
  c.trigger_cooldown_ms = 5000;
  c.intersection_capacity = 0;

  bishfpm_options_t o;
  bishfpm_options_default(&o);
  o.memory_mode = BISHFPM_MEMORY_DYNAMIC;
  bishfpm_t *e = bishfpm_create_with_options(&c, &o);
  assert(e != NULL);

  /* wave 1: 100 distinct ~200-byte patterns force cooldown_str growth */
  char pat[201];
  for (int i = 0; i < 100; i++) {
    memset(pat, 'a' + (i % 26), 192);
    snprintf(pat + 192, 9, "_%04d", i);
    const char *it[] = {pat};
    assert(bishfpm_add_event(e, "g", 1000, it, 1, NULL, NULL) == 1);
  }
  bishfpm_memory_stats_t mem_wave1;
  bishfpm_get_memory_stats(e, &mem_wave1);

  /* wave 2 after expiry: reuses compacted cooldown_str without growing */
  for (int i = 100; i < 200; i++) {
    memset(pat, 'a' + (i % 26), 192);
    snprintf(pat + 192, 9, "_%04d", i);
    const char *it[] = {pat};
    assert(bishfpm_add_event(e, "g", 7000, it, 1, NULL, NULL) == 1);
  }
  bishfpm_memory_stats_t mem_wave2;
  bishfpm_get_memory_stats(e, &mem_wave2);
  assert(mem_wave2.current_bytes == mem_wave1.current_bytes);

  /* saturate cooldown_str with ~3900-byte patterns within one cooldown window
   */
  char parts[16][250];
  const char *wide[16];
  int emitted = 0, suppressed = 0;
  for (int w = 0; w < 90; w++) {
    for (int i = 0; i < 16; i++) {
      memset(parts[i], 'a' + i, 236);
      snprintf(parts[i] + 236, 14, "_%03d_%02d", w, i);
      wide[i] = parts[i];
    }
    int rc = bishfpm_add_event(e, "g", 20000, wide, 16, NULL, NULL);
    assert(rc >= 0);
    if (rc)
      emitted++;
    else
      suppressed++;
  }
  bishfpm_stats_t st;
  bishfpm_get_stats(e, &st);
  assert(emitted >= 60 && suppressed > 0 && st.cooldown_saturation > 0);
  assert(st.memory_current_bytes <= st.memory_bound_bytes);
  bishfpm_free(e);
}

/* intersect string and item pools compact, grow, and evict under wide churn */
static void test_intersect_pool_compaction_and_eviction(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 1.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 2;
  c.max_itemset_order = 128;
  c.topk_k = 64;
  c.max_groups = 1;
  c.facet_capacity = 512;
  c.intersection_capacity = 8;
  c.max_intersections_per_event = 4;
  c.closure_ratio = 0.0;
  c.trigger_cooldown_ms = 0;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);

  /* churn 16 wide (~3900-byte) patterns through an 8-slot intersection index */
  char parts[16][245];
  const char *wide[16];
  for (int w = 0; w < 16; w++) {
    for (int i = 0; i < 16; i++) {
      memset(parts[i], 'a' + i, 235);
      snprintf(parts[i] + 235, 10, "_%02d_%02d", w, i);
      wide[i] = parts[i];
    }
    assert(bishfpm_add_event(e, "g", 1000, wide, 16, NULL, NULL) >= 1);
  }

  /* follow up with two overlapping patterns to confirm intersection still works
   */
  const char *ev1[] = {"c0=v", "c1=v", "c2=v", "x=1"};
  const char *ev2[] = {"c0=v", "c1=v", "c2=v", "y=2"};
  assert(bishfpm_add_event_weighted(e, "g", 1000, ev1, 4, 20, NULL, NULL) >= 1);
  assert(bishfpm_add_event_weighted(e, "g", 1000, ev2, 4, 20, NULL, NULL) >= 1);
  bishfpm_count_bounds_t b;
  assert(bishfpm_pattern_bounds(e, "g", "c0=v\037c1=v\037c2=v", 1000, &b));
  assert(b.resident && b.lower >= 20.0);

  bishfpm_stats_t st;
  bishfpm_get_stats(e, &st);
  assert(st.memory_current_bytes <= st.memory_bound_bytes);
  bishfpm_free(e);
}

/* conservative memory bounds fit default and stream_tsv (topk_k=1024) */
static void test_default_memory_footprint(void) {
  bishfpm_t *def = bishfpm_create(NULL);
  assert(def != NULL);
  bishfpm_stats_t st;
  bishfpm_get_stats(def, &st);
  assert(st.memory_bound_bytes < (80U << 20));
  assert(st.memory_current_bytes <= st.memory_bound_bytes);
  bishfpm_free(def);

  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.topk_k = 1024;
  c.max_groups = 32;
  c.max_itemset_order = 128;
  bishfpm_t *tsv = bishfpm_create(&c);
  assert(tsv != NULL);
  bishfpm_get_stats(tsv, &st);
  assert(st.memory_bound_bytes <= c.max_memory_bytes);
  bishfpm_free(tsv);
}

/* item_surge_ratio threshold monotonicity for share and velocity modes */
static void test_surge_threshold_monotonicity(void) {
  const double share_ratios[3] = {1.5, 2.0, 3.5};
  const int share_expect[3] = {1, 1, 0};
  for (int ri = 0; ri < 3; ri++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.item_surge_ratio = share_ratios[ri];
    c.surge_mode = BISHFPM_SURGE_SHARE;
    c.item_rate_threshold = 2.0;
    c.item_share_threshold = 0.05;
    c.min_pattern_rate = 4.0;
    c.promotion_fraction = 0.05;
    c.trigger_cooldown_ms = 60000;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);

    int alerts = 0;
    /* baseline: target pair appears in 10% of events (1 in 10) for 120s */
    for (int step = 0; step < 600; step++) {
      uint64_t ts = (uint64_t)step * 200;
      const char *ev_target[] = {"env=prod", "k0=target", "k1=target"};
      const char *ev_other[] = {"env=prod", "k0=other", "k1=other"};
      alerts += bishfpm_add_event(
          e, "g", ts, (step % 10 == 0) ? ev_target : ev_other, 3, NULL, NULL);
    }
    assert(alerts == 0);

    /* shift: target pair jumps to 50% share (peak ~2.7x surge) for 20s */
    for (int step = 0; step < 100; step++) {
      uint64_t ts = 120000 + (uint64_t)step * 200;
      const char *ev_target[] = {"env=prod", "k0=target", "k1=target"};
      const char *ev_other[] = {"env=prod", "k0=other", "k1=other"};
      alerts += bishfpm_add_event(
          e, "g", ts, (step % 2 == 0) ? ev_target : ev_other, 3, NULL, NULL);
    }
    assert((alerts > 0) == share_expect[ri]);
    bishfpm_free(e);
  }

  /* velocity surge: 3x volume jump alerts at ratio 2.0, silent at ratio 5.0 */
  const double vel_ratios[2] = {2.0, 5.0};
  const int vel_expect[2] = {1, 0};
  for (int ri = 0; ri < 2; ri++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.item_surge_ratio = vel_ratios[ri];
    c.surge_mode = BISHFPM_SURGE_VELOCITY;
    c.item_rate_threshold = 2.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.05;
    c.trigger_cooldown_ms = 60000;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);

    const char *ev[] = {"svc=api", "op=write"};
    int alerts = 0;
    /* baseline: 1 event/sec for 120s */
    for (int step = 0; step < 120; step++)
      alerts +=
          bishfpm_add_event(e, "g", (uint64_t)step * 1000, ev, 2, NULL, NULL);
    assert(alerts == 0);

    /* 3x volume jump: 3 events/sec for 30s */
    for (int step = 0; step < 90; step++) {
      uint64_t ts = 120000 + (uint64_t)step * 333;
      alerts += bishfpm_add_event(e, "g", ts, ev, 2, NULL, NULL);
    }
    assert((alerts > 0) == vel_expect[ri]);
    bishfpm_free(e);
  }
}

/* slow baseline adapts to persistent shifts and stays ready for new shifts */
static void test_surge_baseline_adaptation(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 3000.0;
  c.baseline_half_life_ms = 30000.0;
  c.item_surge_ratio = 2.0;
  c.surge_mode = BISHFPM_SURGE_SHARE;
  c.item_rate_threshold = 2.0;
  c.item_share_threshold = 0.05;
  c.min_pattern_rate = 5.0;
  c.promotion_fraction = 0.05;
  c.trigger_cooldown_ms = 5000;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);

  const char *normal[] = {"svc=checkout", "err=none", "region=us"};
  const char *shift1[] = {"svc=checkout", "err=timeout", "region=eu"};
  const char *shift2[] = {"svc=checkout", "err=oom", "region=ap"};

  /* phase 1: steady baseline for 90s */
  int p1 = 0;
  for (int i = 0; i < 450; i++)
    p1 += bishfpm_add_event(e, "g", (uint64_t)i * 200, normal, 3, NULL, NULL);
  assert(p1 == 0);

  /* phase 2: shift1 arrives -> surges and alerts */
  capture_t cap1 = {0};
  cap1.expected = "err=timeout\037region=eu";
  for (int i = 0; i < 150; i++)
    bishfpm_add_event(e, "g", 90000 + (uint64_t)i * 200, shift1, 3, capture_cb,
                      &cap1);
  assert(cap1.exact_match >= 1);

  /* phase 3: shift1 persists for 240s (> 8x baseline half-life) */
  for (int i = 0; i < 900; i++)
    bishfpm_add_event(e, "g", 120000 + (uint64_t)i * 200, shift1, 3, NULL,
                      NULL);
  /* after adaptation, alerts must stop even well past cooldown */
  int adapted_alerts = 0;
  for (int i = 0; i < 300; i++)
    adapted_alerts += bishfpm_add_event(e, "g", 300000 + (uint64_t)i * 200,
                                        shift1, 3, NULL, NULL);
  assert(adapted_alerts == 0);

  /* phase 4: shift2 arrives -> immediately surges and alerts */
  capture_t cap2 = {0};
  cap2.expected = "err=oom\037region=ap";
  for (int i = 0; i < 150; i++)
    bishfpm_add_event(e, "g", 360000 + (uint64_t)i * 200, shift2, 3, capture_cb,
                      &cap2);
  assert(cap2.exact_match >= 1);
  bishfpm_free(e);
}

/* baseline_half_life_ms = 0.0 auto-scales identically to 10 * fast half-life */
static void test_surge_auto_baseline_equivalence(void) {
  const bishfpm_surge_mode_t modes[3] = {
      BISHFPM_SURGE_BURST, BISHFPM_SURGE_SHARE, BISHFPM_SURGE_VELOCITY};
  for (int mode = 0; mode < 3; mode++) {
    bishfpm_config_t ca, cb;
    bishfpm_config_default(&ca);
    ca.ewma_half_life_ms = 4000.0;
    ca.baseline_half_life_ms = 0.0;
    ca.item_surge_ratio = 2.0;
    ca.surge_mode = modes[mode];
    ca.item_rate_threshold = 2.0;
    ca.min_pattern_rate = 4.0;
    ca.promotion_fraction = 0.05;
    ca.trigger_cooldown_ms = 10000;
    cb = ca;
    cb.baseline_half_life_ms = 40000.0;

    bishfpm_t *ea = bishfpm_create(&ca);
    bishfpm_t *eb = bishfpm_create(&cb);
    assert(ea && eb);

    int total_a = 0, total_b = 0;
    const char *bg[] = {"env=prod", "k=bg0", "m=bg0"};
    const char *burst[] = {"env=prod", "k=hot", "m=hot"};
    for (int i = 0; i < 100; i++) {
      uint64_t ts = (uint64_t)i * 1000;
      int ra = bishfpm_add_event(ea, "g", ts, bg, 3, NULL, NULL);
      int rb = bishfpm_add_event(eb, "g", ts, bg, 3, NULL, NULL);
      assert(ra == rb);
      total_a += ra;
      total_b += rb;
    }
    for (int i = 0; i < 100; i++) {
      uint64_t ts = 100000 + (uint64_t)i * 150;
      const char **ev = modes[mode] == BISHFPM_SURGE_VELOCITY ? bg : burst;
      int ra = bishfpm_add_event(ea, "g", ts, ev, 3, NULL, NULL);
      int rb = bishfpm_add_event(eb, "g", ts, ev, 3, NULL, NULL);
      assert(ra == rb);
      total_a += ra;
      total_b += rb;
    }
    assert(total_a > 0 && total_a == total_b);
    bishfpm_free(ea);
    bishfpm_free(eb);
  }
}

/* item_surge_ratio > 0 combined with CICLAD intersection across all backends */
static void test_surge_with_ciclad_all_backends(void) {
  char expected[512];
  size_t pos = 0;
  for (int i = 4; i <= 12; i++) {
    if (pos)
      expected[pos++] = BISHFPM_ITEM_DELIM;
    pos += (size_t)snprintf(expected + pos, sizeof(expected) - pos,
                            "f%02d=burst", i);
  }
  expected[pos] = '\0';

  for (int b = 0; b < BACKEND_COUNT; b++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.item_surge_ratio = 2.0;
    c.surge_mode = BISHFPM_SURGE_SHARE;
    c.item_rate_threshold = 2.0;
    c.item_share_threshold = 0.05;
    c.min_pattern_rate = 6.0;
    c.promotion_fraction = 0.05;
    c.topk_k = 64;
    c.max_facets_per_group = 64;
    c.facet_capacity = 32;
    c.intersection_capacity = 64;
    c.max_intersections_per_event = 16;
    c.closure_ratio = 0.90;
    c.trigger_cooldown_ms = 60000;
    c.hash_seed = 42;

    bishfpm_t *e =
        create_backend((backend_kind_t)b, &c, BISHFPM_MEMORY_DYNAMIC);
    assert(e != NULL);

    capture_t cap = {0};
    cap.expected = expected;
    char buf[36][48];
    const char *items[36];
    uint64_t rng = 999;

    /* baseline: 4 steady, 9 uniform, 1 uniform extra, 22 unique noise */
    for (int step = 0; step < 300; step++) {
      uint64_t ts = (uint64_t)step * 300;
      snprintf(buf[0], sizeof(buf[0]), "f00=prod");
      snprintf(buf[1], sizeof(buf[1]), "f01=us-east");
      snprintf(buf[2], sizeof(buf[2]), "f02=POST");
      snprintf(buf[3], sizeof(buf[3]), "f03=v2");
      for (int f = 4; f <= 13; f++) {
        uint64_t r = bishfpm_splitmix64(&rng) % 20;
        snprintf(buf[f], sizeof(buf[f]), "f%02d=bg%02llu", f,
                 (unsigned long long)r);
      }
      for (int f = 14; f < 36; f++)
        snprintf(buf[f], sizeof(buf[f]), "f%02d=noise_%d_%d", f, step, f);
      for (int f = 0; f < 36; f++)
        items[f] = buf[f];
      assert(bishfpm_add_event(e, "g", ts, items, 36, capture_cb, &cap) >= 0);
    }

    /* burst: 9-item core + alternating 10th surging field (f13=alt0 / alt1) */
    for (int step = 0; step < 120; step++) {
      uint64_t ts = 90000 + (uint64_t)step * 100;
      snprintf(buf[0], sizeof(buf[0]), "f00=prod");
      snprintf(buf[1], sizeof(buf[1]), "f01=us-east");
      snprintf(buf[2], sizeof(buf[2]), "f02=POST");
      snprintf(buf[3], sizeof(buf[3]), "f03=v2");
      for (int f = 4; f <= 12; f++)
        snprintf(buf[f], sizeof(buf[f]), "f%02d=burst", f);
      snprintf(buf[13], sizeof(buf[13]), "f13=alt%d", step & 1);
      for (int f = 14; f < 36; f++)
        snprintf(buf[f], sizeof(buf[f]), "f%02d=noise_b_%d_%d", f, step, f);
      for (int f = 0; f < 36; f++)
        items[f] = buf[f];
      assert(bishfpm_add_event(e, "g", ts, items, 36, capture_cb, &cap) >= 0);
    }

    assert(cap.exact_match >= 1);
    assert(cap.leaked_steady == 0);
    assert(cap.leaked_noise == 0);
    bishfpm_free(e);
  }
}

/* surge interaction with atomic preflight, multi-group, late arrivals, and
 * contended FSS facets */
static void test_surge_preflight_multigroup_and_contention(void) {
  /* 1. atomic preflight under item_surge_ratio = 2.0 */
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 5000.0;
  c.baseline_half_life_ms = 60000.0;
  c.item_surge_ratio = 2.0;
  c.surge_mode = BISHFPM_SURGE_SHARE;
  c.item_rate_threshold = 2.0;
  c.min_pattern_rate = 2.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 2;
  c.max_itemset_order = 8;
  c.max_facets_per_group = 64;
  c.trigger_cooldown_ms = 0;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);

  char buf[35][32];
  const char *items[35];
  /* warm 25 steady fields (f00..f24) + 10 varied fields (f25..f34) */
  for (int step = 0; step < 200; step++) {
    uint64_t ts = (uint64_t)step * 300;
    for (int f = 0; f < 25; f++)
      snprintf(buf[f], sizeof(buf[f]), "f%02d=steady", f);
    for (int f = 25; f < 35; f++)
      snprintf(buf[f], sizeof(buf[f]), "f%02d=bg%d", f, step % 15);
    for (int f = 0; f < 35; f++)
      items[f] = buf[f];
    assert(bishfpm_add_event(e, "g", ts, items, 35, NULL, NULL) >= 0);
  }

  /* 35-field event with 25 steady (filtered by surge) + 5 surging (<= 8):
   * must be accepted cleanly */
  for (int step = 0; step < 20; step++) {
    uint64_t ts = 60000 + (uint64_t)step * 100;
    for (int f = 0; f < 25; f++)
      snprintf(buf[f], sizeof(buf[f]), "f%02d=steady", f);
    for (int f = 25; f < 30; f++)
      snprintf(buf[f], sizeof(buf[f]), "f%02d=surge1", f);
    for (int f = 30; f < 35; f++)
      snprintf(buf[f], sizeof(buf[f]), "f%02d=bg%d", f, step % 15);
    for (int f = 0; f < 35; f++)
      items[f] = buf[f];
    assert(bishfpm_add_event(e, "g", ts, items, 35, NULL, NULL) >= 0);
  }

  /* heat 5 more surging fields separately (f30..f34) */
  const char *surge2[5];
  char s2buf[5][32];
  for (int f = 0; f < 5; f++) {
    snprintf(s2buf[f], sizeof(s2buf[f]), "f%02d=surge2", 30 + f);
    surge2[f] = s2buf[f];
  }
  assert(bishfpm_add_event_weighted(e, "g", 62000, surge2, 5, 10, NULL, NULL) >=
         0);

  /* now combine all 10 surging fields + 25 steady fields -> 10 elevated > 8
   * must reject atomically with zero mutation */
  for (int f = 0; f < 25; f++)
    snprintf(buf[f], sizeof(buf[f]), "f%02d=steady", f);
  for (int f = 25; f < 30; f++)
    snprintf(buf[f], sizeof(buf[f]), "f%02d=surge1", f);
  for (int f = 30; f < 35; f++)
    snprintf(buf[f], sizeof(buf[f]), "f%02d=surge2", f);
  for (int f = 0; f < 35; f++)
    items[f] = buf[f];
  double g_before = bishfpm_group_rate(e, "g", 62000);
  assert(bishfpm_add_event(e, "g", 62000, items, 35, NULL, NULL) == -1);
  assert(bishfpm_group_rate(e, "g", 62000) == g_before);
  bishfpm_rejection_stats_t rej;
  bishfpm_get_rejection_stats(e, &rej);
  assert(rej.candidate_limit == 1);
  bishfpm_free(e);

  /* 2. multi-group isolation + late/weighted events + contended FSS facet */
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 5000.0;
  c.baseline_half_life_ms = 60000.0;
  c.item_surge_ratio = 2.0;
  c.surge_mode = BISHFPM_SURGE_SHARE;
  c.item_rate_threshold = 2.0;
  c.min_pattern_rate = 5.0;
  c.promotion_fraction = 0.05;
  c.facet_capacity = 4; /* tight facet forces sketch spills */
  c.max_groups = 4;
  c.trigger_cooldown_ms = 60000;

  e = bishfpm_create(&c);
  assert(e != NULL);

  int hot_alerts = 0, calm_alerts = 0;
  for (int step = 0; step < 200; step++) {
    uint64_t ts = (uint64_t)step * 300;
    char a[32], b[32];
    snprintf(a, sizeof(a), "k0=bg%d", step % 12);
    snprintf(b, sizeof(b), "k1=bg%d", step % 12);
    const char *ev[] = {"env=prod", a, b};
    hot_alerts += bishfpm_add_event(e, "hot", ts, ev, 3, NULL, NULL);
    calm_alerts += bishfpm_add_event(e, "calm", ts, ev, 3, NULL, NULL);
  }
  assert(hot_alerts == 0 && calm_alerts == 0);

  /* inject late and weighted events on hot group while calm stays steady */
  for (int step = 0; step < 40; step++) {
    uint64_t ts = 60000 + (uint64_t)step * 150;
    uint64_t hot_ts = (step % 5 == 0) ? ts - 1500 : ts;
    const char *atk[] = {"env=prod", "k0=attack", "k1=attack"};
    hot_alerts +=
        bishfpm_add_event_weighted(e, "hot", hot_ts, atk, 3, 2, NULL, NULL);
    char a[32], b[32];
    snprintf(a, sizeof(a), "k0=bg%d", step % 12);
    snprintf(b, sizeof(b), "k1=bg%d", step % 12);
    const char *steady[] = {"env=prod", a, b};
    calm_alerts += bishfpm_add_event(e, "calm", ts, steady, 3, NULL, NULL);
  }
  assert(hot_alerts >= 1);
  assert(calm_alerts == 0);
  bishfpm_free(e);
}

/* preflight must match actual intra-event facet updates and roll back facets */
static void test_preflight_facet_collision_and_rollback(void) {
  /* 1. intra-event FSS sketch bucket collision on a full facet */
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 0.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 1;
  c.max_itemset_order = 1;
  c.facet_delimiter = '\0';
  c.facet_capacity = 2;
  c.max_groups = 1;
  c.trigger_cooldown_ms = 0;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);
  const char *i1[] = {"inc1"}, *i2[] = {"inc2"};
  assert(bishfpm_add_event_weighted(e, "g", 1000, i1, 1, 10, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e, "g", 1000, i2, 1, 10, NULL, NULL) == 1);

  /* find two distinct non-resident keys that collide in the 8-cell sketch */
  char cand[20][16];
  int found = 0;
  const char *k1 = NULL, *k2 = NULL;
  for (int i = 0; i < 20; i++)
    snprintf(cand[i], sizeof(cand[i]), "probe_%d", i);
  for (int i = 0; i < 20 && !found; i++) {
    uint64_t hi = bishfpm_murmur3_64(cand[i], strlen(cand[i]), c.hash_seed);
    for (int j = i + 1; j < 20; j++) {
      uint64_t hj = bishfpm_murmur3_64(cand[j], strlen(cand[j]), c.hash_seed);
      if ((hi % 8U) == (hj % 8U)) {
        k1 = cand[i];
        k2 = cand[j];
        found = 1;
        break;
      }
    }
  }
  assert(found);

  /* weight 6 < 10: k1 spills 6 to sketch, k2 sees 6+6=12 >= 10 -> elevated=2 */
  const char *ev[] = {"inc1", k1, k2};
  assert(bishfpm_add_event_weighted(e, "g", 1000, ev, 3, 6, NULL, NULL) == -1);
  assert(fabs(bishfpm_group_rate(e, "g", 1000) - 20.0) < 1e-6);
  assert(fabs(bishfpm_item_rate(e, "g", "inc1", 1000) - 10.0) < 1e-6);
  assert(fabs(bishfpm_item_rate(e, "g", "inc2", 1000) - 10.0) < 1e-6);
  assert(bishfpm_item_rate(e, "g", k1, 1000) == 0.0);
  assert(bishfpm_item_rate(e, "g", k2, 1000) == 0.0);
  bishfpm_rejection_stats_t rej;
  bishfpm_get_rejection_stats(e, &rej);
  assert(rej.candidate_limit == 1);
  bishfpm_free(e);

  /* 2. rejected events must not retain newly created prefix facet slots */
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 0.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 1;
  c.max_itemset_order = 1;
  c.facet_delimiter = '=';
  c.max_facets_per_group = 3; /* default facet 0 + 2 prefix slots */
  c.facet_capacity = 4;
  c.max_groups = 1;
  c.trigger_cooldown_ms = 0;

  e = bishfpm_create(&c);
  assert(e != NULL);
  const char *seed[] = {"seed"};
  assert(bishfpm_add_event(e, "g", 1000, seed, 1, NULL, NULL) == 1);
  const char *bad_ev[] = {"p1=a", "p2=b"};
  assert(bishfpm_add_event(e, "g", 1000, bad_ev, 2, NULL, NULL) == -1);
  const char *ok1[] = {"p3=c"}, *ok2[] = {"p4=d"};
  assert(bishfpm_add_event(e, "g", 1000, ok1, 1, NULL, NULL) == 1);
  assert(bishfpm_add_event(e, "g", 1000, ok2, 1, NULL, NULL) == 1);
  assert(fabs(bishfpm_item_rate(e, "g", "p3=c", 1000) - 1.0) < 1e-6);
  assert(fabs(bishfpm_item_rate(e, "g", "p4=d", 1000) - 1.0) < 1e-6);
  assert(bishfpm_item_rate(e, "g", "p1=a", 1000) == 0.0);
  bishfpm_free(e);

  /* 3. rollback preserves exact heap order across equal-rate tied entries */
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 0.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 1;
  c.max_itemset_order = 1;
  c.facet_delimiter = '\0';
  c.facet_capacity = 2;
  c.max_groups = 1;
  c.trigger_cooldown_ms = 0;

  bishfpm_t *e1 = bishfpm_create(&c);
  bishfpm_t *e2 = bishfpm_create(&c);
  assert(e1 && e2);
  const char *t1[] = {"t1"}, *t2[] = {"t2"};
  assert(bishfpm_add_event_weighted(e1, "g", 1000, t1, 1, 10, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e1, "g", 1000, t2, 1, 10, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e2, "g", 1000, t1, 1, 10, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e2, "g", 1000, t2, 1, 10, NULL, NULL) == 1);
  /* force t1 to sift below tied t2, then reject and undo on e1 only */
  const char *rej_ev[] = {"t1", "t3"};
  assert(bishfpm_add_event_weighted(e1, "g", 1000, rej_ev, 2, 15, NULL, NULL) ==
         -1);
  const char *evict[] = {"evictor"};
  assert(bishfpm_add_event_weighted(e1, "g", 1000, evict, 1, 100, NULL, NULL) ==
         1);
  assert(bishfpm_add_event_weighted(e2, "g", 1000, evict, 1, 100, NULL, NULL) ==
         1);
  assert(bishfpm_item_rate(e1, "g", "t1", 1000) ==
         bishfpm_item_rate(e2, "g", "t1", 1000));
  assert(bishfpm_item_rate(e1, "g", "t2", 1000) ==
         bishfpm_item_rate(e2, "g", "t2", 1000));
  bishfpm_free(e1);
  bishfpm_free(e2);
}

/* evicted patterns must not generate ghost intersections */
static void test_intersect_evicted_ghost_skipped(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 1.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 2;
  c.max_itemset_order = 8;
  c.topk_k = 2;
  c.max_groups = 1;
  c.intersection_capacity = 8;
  c.max_intersections_per_event = 4;
  c.closure_ratio = 0.0;
  c.trigger_cooldown_ms = 0;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);
  const char *r1[] = {"a", "b", "c"};
  const char *x1[] = {"x1", "x2"};
  const char *x2[] = {"y1", "y2"};
  assert(bishfpm_add_event(e, "g", 1000, r1, 3, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e, "g", 1000, x1, 2, 50, NULL, NULL) == 1);
  assert(bishfpm_add_event_weighted(e, "g", 1000, x2, 2, 50, NULL, NULL) == 1);
  /* r1 is now evicted from topk; {a,b,d} must not intersect ghost r1 */
  bishfpm_stats_t before, after;
  bishfpm_get_stats(e, &before);
  const char *ev[] = {"a", "b", "d"};
  assert(bishfpm_add_event(e, "g", 1000, ev, 3, NULL, NULL) >= 0);
  bishfpm_get_stats(e, &after);
  assert(after.candidates_evaluated - before.candidates_evaluated == 1);
  bishfpm_count_bounds_t b;
  assert(bishfpm_pattern_bounds(e, "g", "a\037b", 1000, &b));
  assert(!b.resident);
  bishfpm_free(e);
}

/* very late events with fast_weight==0 must not create a false surge */
static void test_late_event_no_false_share_surge(void) {
  const bishfpm_surge_mode_t modes[2] = {BISHFPM_SURGE_SHARE,
                                         BISHFPM_SURGE_BURST};
  for (int mi = 0; mi < 2; mi++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 100.0;
    c.baseline_half_life_ms = 10000.0;
    c.item_surge_ratio = 1.5;
    c.surge_mode = modes[mi];
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 0.0;
    /* at dt == fast_half, alternating ab/cd oscillates to s_f=0.667 (gain 0.333
     * vs b=0.5); promotion_fraction=0.80 sets q1=0.40, silent unless b drops */
    c.promotion_fraction = modes[mi] == BISHFPM_SURGE_BURST ? 0.80 : 0.0;
    c.min_itemset_order = 2;
    c.max_itemset_order = 4;
    c.trigger_cooldown_ms = 0;
    c.max_groups = 1;

    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *ab[] = {"a", "b"}, *cd[] = {"c", "d"};
    for (uint64_t step = 0; step <= 2001; step++) {
      uint64_t ts = step * 100;
      assert(bishfpm_add_event(e, "g", ts, (step & 1) ? ab : cd, 2, NULL,
                               NULL) == 0);
    }
    /* 2000 fast half-lives late -> effective_weight == 0, slow_weight > 0 */
    int alerts =
        bishfpm_add_event_weighted(e, "g", 0, ab, 2, UINT32_MAX, NULL, NULL);
    assert(alerts == 0);
    bishfpm_free(e);
  }
}

/* one-slot intersection index must retain a full 128-item pattern */
static void test_intersect_single_slot_128_items(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 1.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 2;
  c.max_itemset_order = BISHFPM_MAX_ITEMSET_ORDER;
  c.facet_delimiter = '\0';
  c.facet_capacity = 256;
  c.intersection_capacity = 1;
  c.max_intersections_per_event = 1;
  c.closure_ratio = 0.0;
  c.trigger_cooldown_ms = 0;
  c.max_groups = 1;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);
  char names[BISHFPM_MAX_ITEMSET_ORDER][8];
  const char *all[BISHFPM_MAX_ITEMSET_ORDER];
  for (unsigned i = 0; i < BISHFPM_MAX_ITEMSET_ORDER; i++) {
    snprintf(names[i], sizeof(names[i]), "i%03u", i);
    all[i] = names[i];
  }
  assert(bishfpm_add_event(e, "g", 1000, all, BISHFPM_MAX_ITEMSET_ORDER, NULL,
                           NULL) == 1);
  const char *overlap[] = {"i000", "i001", "extra"};
  assert(bishfpm_add_event(e, "g", 1000, overlap, 3, NULL, NULL) >= 1);
  bishfpm_count_bounds_t b;
  assert(bishfpm_pattern_bounds(e, "g", "i000\037i001", 1000, &b));
  assert(b.resident && b.lower >= 1.0);
  bishfpm_free(e);
}

/* a superset evicted during pass 1 must not closure-suppress a resident subset
 */
static void test_closure_requires_live_residency(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 1.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 2;
  c.max_itemset_order = 3;
  c.topk_k = 1;
  c.intersection_capacity = 8;
  c.max_intersections_per_event = 4;
  c.closure_ratio = 0.5;
  c.trigger_cooldown_ms = 0;
  c.max_groups = 1;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);
  const char *ab[] = {"a", "b"};
  const char *abc[] = {"a", "b", "c"};
  assert(bishfpm_add_event(e, "g", 1000, ab, 2, NULL, NULL) == 1);
  /* pass 1: abc replaces ab, then intersection ab replaces abc; abc is no
   * longer resident so it must neither emit an alert nor suppress ab */
  capture_t cap = {0};
  cap.expected = "a\037b";
  int alerts =
      bishfpm_add_event_weighted(e, "g", 1000, abc, 3, 2, capture_cb, &cap);
  assert(alerts == 1 && cap.total == 1 && cap.exact_match == 1);
  bishfpm_free(e);
}

typedef struct {
  char pats[8][32];
  double rates[8];
  size_t count;
  const char *ghost;
  int hide_ghost;
  int reject_prepare;
  size_t last_cand_count;
  const char *decay_target;
  double decay_to;
} mock_store_t;

static int mock_plan(const bishfpm_config_t *c, const void *cfg, size_t sz,
                     bishfpm_store_plan_t *out) {
  (void)c;
  (void)cfg;
  (void)sz;
  memset(out, 0, sizeof(*out));
  out->engine_peak_bytes = 64;
  out->group_peak_bytes = 64;
  out->min_order = 1;
  out->max_order = BISHFPM_MAX_ITEMSET_ORDER;
  return 1;
}

static int mock_clone_cfg(const bishfpm_store_host_t *h,
                          const bishfpm_config_t *c, const void *cfg, size_t sz,
                          void **out) {
  (void)h;
  (void)c;
  if (!cfg || sz != sizeof(mock_store_t *))
    return 0;
  *out = *(mock_store_t *const *)cfg;
  return 1;
}

static void mock_noop_destroy(const bishfpm_store_host_t *h, void *p) {
  (void)h;
  (void)p;
}

static int mock_create(const bishfpm_store_host_t *h, const void *cfg,
                       void **out) {
  (void)h;
  *out = (void *)cfg;
  return 1;
}

static int mock_prepare(void *st, const bishfpm_store_event_t *ev, void **tok) {
  mock_store_t *m = st;
  m->last_cand_count = ev->candidate_count;
  *tok = NULL;
  return m->reject_prepare ? 0 : 1;
}

static void mock_noop_tok(void *st, void *tok) {
  (void)st;
  (void)tok;
}

static size_t mock_prune(void *st, uint64_t t, double cutoff) {
  (void)st;
  (void)t;
  (void)cutoff;
  return 0;
}

static void mock_snapshot(const void *st, bishfpm_store_snapshot_t *out) {
  const mock_store_t *m = st;
  memset(out, 0, sizeof(*out));
  out->resident_patterns = m->count;
  out->resident_capacity = 8;
}

static bishfpm_store_count_t mock_update(void *st, const char *pat, size_t len,
                                         uint64_t t, double w, uint64_t h) {
  (void)t;
  (void)h;
  mock_store_t *m = st;
  bishfpm_store_count_t res = {0};
  /* if updating a different pattern, optionally decay decay_target in place */
  if (m->decay_target && (strlen(m->decay_target) != len ||
                          memcmp(m->decay_target, pat, len) != 0)) {
    for (size_t i = 0; i < m->count; i++) {
      if (strcmp(m->pats[i], m->decay_target) == 0)
        m->rates[i] = m->decay_to;
    }
  }
  for (size_t i = 0; i < m->count; i++) {
    if (strlen(m->pats[i]) == len && memcmp(m->pats[i], pat, len) == 0) {
      m->rates[i] += w;
      res.lower = m->rates[i];
      res.upper = m->rates[i];
      res.known = 1;
      res.resident = 1;
      res.outcome = BISHFPM_UPDATE_RESIDENT;
      return res;
    }
  }
  if (m->count < 8 && len < sizeof(m->pats[0])) {
    memcpy(m->pats[m->count], pat, len);
    m->pats[m->count][len] = '\0';
    m->rates[m->count] = w;
    m->count++;
    res.lower = w;
    res.upper = w;
    res.known = 1;
    res.resident = 1;
    res.outcome = BISHFPM_UPDATE_ADMITTED;
  }
  return res;
}

static bishfpm_store_count_t mock_query(const void *st, const char *pat,
                                        size_t len, uint64_t t, uint64_t h) {
  (void)t;
  (void)h;
  const mock_store_t *m = st;
  bishfpm_store_count_t res = {0};
  res.known = 1;
  if (m->hide_ghost && m->ghost && strlen(m->ghost) == len &&
      memcmp(m->ghost, pat, len) == 0)
    return res;
  for (size_t i = 0; i < m->count; i++) {
    if (strlen(m->pats[i]) == len && memcmp(m->pats[i], pat, len) == 0) {
      res.lower = m->rates[i];
      res.upper = m->rates[i];
      res.resident = 1;
      return res;
    }
  }
  return res;
}

static bishfpm_store_descriptor_t make_mock_desc(void) {
  bishfpm_store_descriptor_t desc;
  memset(&desc, 0, sizeof(desc));
  desc.abi_version = BISHFPM_STORE_ABI_V2;
  desc.struct_size = BISHFPM_STORE_DESCRIPTOR_V2_SIZE;
  desc.representation = BISHFPM_STORE_TEXT;
  desc.capabilities =
      BISHFPM_STORE_RESIDENT_BOUNDS | BISHFPM_STORE_ABSENT_BOUNDS;
  desc.plan = mock_plan;
  desc.clone_config = mock_clone_cfg;
  desc.destroy_config = mock_noop_destroy;
  desc.create = mock_create;
  desc.destroy = mock_noop_destroy;
  desc.prepare_event = mock_prepare;
  desc.cancel_event = mock_noop_tok;
  desc.commit_prepared = mock_noop_tok;
  desc.finish_event = mock_noop_tok;
  desc.update_text = mock_update;
  desc.query_text = mock_query;
  desc.prune = mock_prune;
  desc.snapshot = mock_snapshot;
  return desc;
}

typedef struct {
  int total;
  int saw_abc;
  double abc_rate;
} rate_cap_t;

static void rate_cap_cb(const char *grp, const bishfpm_trigger_t *t, void *ud) {
  (void)grp;
  rate_cap_t *rc = ud;
  rc->total++;
  if (strcmp(t->pattern, "a\037b\037c") == 0) {
    rc->saw_abc++;
    rc->abc_rate = t->pattern_rate;
  }
}

/* Pass 2 must use the post-pass-1 live score for promotion and callbacks */
static void test_pass2_uses_live_score(void) {
  bishfpm_store_descriptor_t desc = make_mock_desc();
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 5.0;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 2;
  c.max_itemset_order = 3;
  c.intersection_capacity = 8;
  c.max_intersections_per_event = 4;
  c.closure_ratio = 0.0;
  c.trigger_cooldown_ms = 0;
  c.max_groups = 1;

  bishfpm_store_engine_options_t opt;
  bishfpm_store_engine_options_default(&opt);
  const char *ab[] = {"a", "b"};
  const char *abc[] = {"a", "b", "c"};

  /* 1. later Pass-1 candidate decays abc from 10 below min_pattern_rate (3) */
  {
    mock_store_t mock;
    memset(&mock, 0, sizeof(mock));
    mock_store_t *mp = &mock;
    bishfpm_t *e = bishfpm_create_with_store(&c, &opt, &desc, &mp, sizeof(mp));
    assert(e != NULL);
    assert(bishfpm_add_event_weighted(e, "g", 1000, ab, 2, 1, NULL, NULL) == 0);
    mock.decay_target = "a\037b\037c";
    mock.decay_to = 3.0;
    rate_cap_t rc = {0};
    int alerts =
        bishfpm_add_event_weighted(e, "g", 1000, abc, 3, 10, rate_cap_cb, &rc);
    assert(alerts == 1 && rc.total == 1 && rc.saw_abc == 0);
    bishfpm_free(e);
  }

  /* 2. later Pass-1 candidate decays abc from 10 to 7 (>= 5): callback must
   * report live score 7.0, not stale 10.0 */
  {
    mock_store_t mock;
    memset(&mock, 0, sizeof(mock));
    mock_store_t *mp = &mock;
    bishfpm_t *e = bishfpm_create_with_store(&c, &opt, &desc, &mp, sizeof(mp));
    assert(e != NULL);
    assert(bishfpm_add_event_weighted(e, "g", 1000, ab, 2, 1, NULL, NULL) == 0);
    mock.decay_target = "a\037b\037c";
    mock.decay_to = 7.0;
    rate_cap_t rc = {0};
    int alerts =
        bishfpm_add_event_weighted(e, "g", 1000, abc, 3, 10, rate_cap_cb, &rc);
    assert(alerts == 2 && rc.total == 2 && rc.saw_abc == 1 &&
           rc.abc_rate == 7.0);
    bishfpm_free(e);
  }
}

/* rejection after intersection collection must defer ghost eviction until
 * commit and roll back cleanly on both plugin and built-in stores */
static void test_rejected_event_defers_intersect_eviction(void) {
  /* 1. plugin store: collect_wide_candidates runs before prepare_event;
   * rejecting in prepare_event must preserve ghost abc for the next event */
  {
    bishfpm_store_descriptor_t desc = make_mock_desc();
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 1.0;
    c.promotion_fraction = 0.0;
    c.min_itemset_order = 2;
    c.max_itemset_order = 3;
    c.intersection_capacity = 8;
    c.max_intersections_per_event = 4;
    c.closure_ratio = 0.0;
    c.trigger_cooldown_ms = 0;
    c.max_groups = 1;

    bishfpm_store_engine_options_t opt;
    bishfpm_store_engine_options_default(&opt);
    mock_store_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.ghost = "a\037b\037c";
    mock_store_t *mp = &mock;
    bishfpm_t *e = bishfpm_create_with_store(&c, &opt, &desc, &mp, sizeof(mp));
    assert(e != NULL);

    const char *abc[] = {"a", "b", "c"};
    const char *abd[] = {"a", "b", "d"};
    const char *abe[] = {"a", "b", "e"};
    assert(bishfpm_add_event(e, "g", 1000, abc, 3, NULL, NULL) == 1);

    /* hide abc so collect_wide_candidates visits it as a ghost (only root abd
     * reaches prepare_event), then reject in prepare_event */
    mock.hide_ghost = 1;
    mock.reject_prepare = 1;
    assert(bishfpm_add_event(e, "g", 1000, abd, 3, NULL, NULL) == -1);
    assert(mock.last_cand_count == 1);

    /* restore residency and assert abc still produces intersection a\037b */
    mock.hide_ghost = 0;
    mock.reject_prepare = 0;
    capture_t cap = {0};
    cap.expected = "a\037b";
    assert(bishfpm_add_event(e, "g", 1000, abe, 3, capture_cb, &cap) >= 1);
    assert(cap.exact_match == 1);
    bishfpm_free(e);
  }

  /* 2. built-in store: collect_wide_candidates visits ghost abc before
   * topk_str_reserve_batch rejects at the memory cap */
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 1000000.0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.item_rate_threshold = 0.0;
  c.min_pattern_rate = 1e100;
  c.promotion_fraction = 0.0;
  c.min_itemset_order = 2;
  c.max_itemset_order = 4;
  c.topk_k = 1;
  c.facet_delimiter = '\0';
  c.max_facets_per_group = 1;
  c.facet_capacity = 8;
  c.intersection_capacity = 4;
  c.max_intersections_per_event = 4;
  c.closure_ratio = 0.0;
  c.trigger_cooldown_ms = 0;
  c.max_groups = 1;
  c.max_event_items = 4;
  c.max_memory_bytes = 1U << 20;

  bishfpm_options_t opt;
  bishfpm_options_default(&opt);
  opt.memory_mode = BISHFPM_MEMORY_DYNAMIC;

  const char *abc[] = {"a", "b", "c"};
  const char *xy[] = {"x", "y"};
  char huge1[140], huge2[140];
  memset(huge1, 'z', sizeof(huge1) - 1);
  huge1[sizeof(huge1) - 1] = '\0';
  memset(huge2, 'w', sizeof(huge2) - 1);
  huge2[sizeof(huge2) - 1] = '\0';
  const char *abz[] = {"a", "b", huge1, huge2};

  bishfpm_t *probe = bishfpm_create_with_options(&c, &opt);
  assert(probe != NULL);
  assert(bishfpm_add_event(probe, "g", 1000, abc, 3, NULL, NULL) == 0);
  assert(bishfpm_add_event_weighted(probe, "g", 1000, xy, 2, 2, NULL, NULL) ==
         0);
  bishfpm_memory_stats_t pm;
  bishfpm_get_memory_stats(probe, &pm);
  size_t base_bytes = pm.current_bytes;
  bishfpm_free(probe);

  c.max_memory_bytes = base_bytes + 128;
  bishfpm_t *e = bishfpm_create_with_options(&c, &opt);
  assert(e != NULL);
  assert(bishfpm_add_event(e, "g", 1000, abc, 3, NULL, NULL) == 0);
  assert(bishfpm_add_event_weighted(e, "g", 1000, xy, 2, 2, NULL, NULL) == 0);
  assert(bishfpm_add_event_weighted(e, "g", 1000, abz, 4, 5, NULL, NULL) == -1);
  assert(bishfpm_group_rate(e, "g", 1000) == 3.0);
  assert(bishfpm_item_rate(e, "g", huge1, 1000) == 0.0);
  bishfpm_count_bounds_t b;
  assert(bishfpm_pattern_bounds(e, "g", "x\037y", 1000, &b) && b.resident);
  bishfpm_rejection_stats_t rej;
  bishfpm_get_rejection_stats(e, &rej);
  assert(rej.allocation_failure == 1);
  bishfpm_free(e);
}

/* explicit burst mixture model removes common-item ceiling across backends */
static void test_burst_surge_model(void) {
  const char *expected = "asn=AS64500\037country=US\037route=/checkout";
  for (int b = 0; b < BACKEND_COUNT; b++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    assert(c.surge_mode == BISHFPM_SURGE_BURST);
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.item_rate_threshold = 2.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.15;
    c.trigger_cooldown_ms = 60000;
    c.hash_seed = 99;

    bishfpm_t *e =
        create_backend((backend_kind_t)b, &c, BISHFPM_MEMORY_CONSERVATIVE);
    assert(e != NULL);
    capture_t cap = {0};
    cap.expected = expected;

    /* baseline: f00=prod is 100%, country=US is 60% (above 2x ratio ceiling) */
    const char *routes[4] = {"route=/a", "route=/b", "route=/c", "route=/d"};
    const char *asns[4] = {"asn=AS1", "asn=AS2", "asn=AS3", "asn=AS4"};
    for (int i = 0; i < 300; i++) {
      const char *country = (i % 5 < 3) ? "country=US" : "country=DE";
      const char *bg[] = {"f00=prod", country, routes[i % 4],
                          asns[(i / 4) % 4]};
      assert(bishfpm_add_event(e, "g", (uint64_t)i * 400, bg, 4, capture_cb,
                               &cap) >= 0);
    }
    assert(cap.total == 0);

    /* burst: common country=US participates alongside rare asn and route */
    for (int i = 0; i < 50; i++) {
      const char *burst[] = {"f00=prod", "country=US", "asn=AS64500",
                             "route=/checkout"};
      assert(bishfpm_add_event(e, "g", 120000 + (uint64_t)i * 100, burst, 4,
                               capture_cb, &cap) >= 0);
    }
    assert(cap.exact_match >= 1);
    assert(cap.leaked_steady == 0);
    bishfpm_free(e);
  }

  /* contrast: multiplicative share ratio 2.0 cannot elevate 60% country=US */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.surge_mode = BISHFPM_SURGE_SHARE;
    c.item_surge_ratio = 2.0;
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.item_rate_threshold = 2.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.15;
    c.trigger_cooldown_ms = 60000;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    capture_t cap = {0};
    cap.expected = expected;
    const char *routes[4] = {"route=/a", "route=/b", "route=/c", "route=/d"};
    const char *asns[4] = {"asn=AS1", "asn=AS2", "asn=AS3", "asn=AS4"};
    for (int i = 0; i < 300; i++) {
      const char *country = (i % 5 < 3) ? "country=US" : "country=DE";
      const char *bg[] = {"f00=prod", country, routes[i % 4],
                          asns[(i / 4) % 4]};
      assert(bishfpm_add_event(e, "g", (uint64_t)i * 400, bg, 4, capture_cb,
                               &cap) >= 0);
    }
    for (int i = 0; i < 50; i++) {
      const char *burst[] = {"f00=prod", "country=US", "asn=AS64500",
                             "route=/checkout"};
      assert(bishfpm_add_event(e, "g", 120000 + (uint64_t)i * 100, burst, 4,
                               capture_cb, &cap) >= 0);
    }
    assert(cap.exact_match == 0);
    assert(cap.total >= 1);
    bishfpm_free(e);
  }

  /* non-participating common item drops in share and never leaks into burst */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.item_rate_threshold = 2.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.15;
    c.trigger_cooldown_ms = 60000;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    capture_t cap = {0};
    cap.expected = "asn=AS64500\037country=JP\037route=/checkout";
    for (int i = 0; i < 300; i++) {
      const char *country = (i % 5 < 3) ? "country=US" : "country=DE";
      const char *bg[] = {"f00=prod", country, "asn=AS1", "route=/home"};
      assert(bishfpm_add_event(e, "g", (uint64_t)i * 400, bg, 4, capture_cb,
                               &cap) >= 0);
    }
    for (int i = 0; i < 50; i++) {
      const char *burst[] = {"f00=prod", "country=JP", "asn=AS64500",
                             "route=/checkout"};
      assert(bishfpm_add_event(e, "g", 120000 + (uint64_t)i * 100, burst, 4,
                               capture_cb, &cap) >= 0);
    }
    assert(cap.exact_match >= 1);
    assert(cap.leaked_steady == 0);
    bishfpm_free(e);
  }

  /* item_surge_ratio is ignored in BURST mode; promotion_fraction drives bar */
  {
    const double fracs[2] = {0.10, 0.80};
    const int expect[2] = {1, 0};
    for (int fi = 0; fi < 2; fi++) {
      bishfpm_config_t c;
      bishfpm_config_default(&c);
      c.ewma_half_life_ms = 5000.0;
      c.baseline_half_life_ms = 60000.0;
      c.item_surge_ratio = fi == 0 ? 0.0 : 100.0;
      c.item_rate_threshold = 2.0;
      c.min_pattern_rate = 4.0;
      c.promotion_fraction = fracs[fi];
      c.trigger_cooldown_ms = 60000;
      bishfpm_t *e = bishfpm_create(&c);
      assert(e != NULL);
      int alerts = 0;
      for (int i = 0; i < 300; i++) {
        const char *bg[] = {"f00=prod", "k=bg", "m=bg"};
        alerts +=
            bishfpm_add_event(e, "g", (uint64_t)i * 400, bg, 3, NULL, NULL);
      }
      assert(alerts == 0);
      /* ~40% interleaved burst: clears 0.10 bar, stays below 0.80 bar */
      for (int i = 0; i < 100; i++) {
        const char *bg[] = {"f00=prod", "k=bg", "m=bg"};
        const char *burst[] = {"f00=prod", "k=hot", "m=hot"};
        alerts += bishfpm_add_event(e, "g", 120000 + (uint64_t)i * 200,
                                    (i % 5 < 2) ? burst : bg, 3, NULL, NULL);
      }
      assert((alerts > 0) == expect[fi]);
      bishfpm_free(e);
    }
  }

  /* min_pattern_rate alone (promotion_fraction == 0) derives q1 = 0.5*m/G_f */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.item_rate_threshold = 2.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.trigger_cooldown_ms = 60000;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    int alerts = 0;
    for (int i = 0; i < 200; i++) {
      const char *bg[] = {"f00=prod", "k=bg", "m=bg"};
      alerts += bishfpm_add_event(e, "g", (uint64_t)i * 400, bg, 3, NULL, NULL);
    }
    assert(alerts == 0);
    for (int i = 0; i < 30; i++) {
      const char *burst[] = {"f00=prod", "k=hot", "m=hot"};
      alerts += bishfpm_add_event(e, "g", 80000 + (uint64_t)i * 100, burst, 3,
                                  NULL, NULL);
    }
    assert(alerts >= 1);
    bishfpm_free(e);
  }
}

/* pruning weak fast items must preserve slow baselines in BURST mode */
static void test_burst_prune_preserves_baseline(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.ewma_half_life_ms = 5000.0;
  c.baseline_half_life_ms = 60000.0;
  c.item_rate_threshold = 1.0;
  c.min_pattern_rate = 1.0;
  c.promotion_fraction = 0.20;
  c.trigger_cooldown_ms = 0;

  bishfpm_t *e = bishfpm_create(&c);
  assert(e != NULL);
  const char *s0[] = {"hb=alive", "k0=steady", "k1=steady"};
  const char *s1[] = {"hb=alive", "k0=other", "k1=other"};
  int alerts = 0;
  for (int i = 0; i < 300; i++) {
    alerts += bishfpm_add_event(e, "g", (uint64_t)i * 400, (i & 1) ? s0 : s1, 3,
                                NULL, NULL);
  }
  assert(alerts == 0);

  /* prune k0/k1 (fast ~9 each, slow ~50 each) while keeping group alive
   * (group fast ~18, group slow ~100); baselines move into sketch */
  double gr = bishfpm_group_rate(e, "g", 120000);
  double kr = bishfpm_item_rate(e, "g", "k0=steady", 120000);
  assert(kr > 0.0 && kr < gr);
  double cutoff = 0.5 * (kr + gr);
  assert(bishfpm_prune(e, 120000, cutoff) == 0);
  assert(bishfpm_item_rate(e, "g", "k0=steady", 120000) == 0.0);

  /* resuming identical steady traffic must not trigger false BURST alerts */
  for (int i = 0; i < 40; i++) {
    uint64_t ts = 120400 + (uint64_t)i * 400;
    alerts += bishfpm_add_event(e, "g", ts, (i & 1) ? s0 : s1, 3, NULL, NULL);
  }
  assert(alerts == 0);

  /* genuine burst after prune still alerts cleanly */
  const char *burst[] = {"hb=alive", "k0=hot", "k1=hot"};
  for (int i = 0; i < 20; i++) {
    uint64_t ts = 136400 + (uint64_t)i * 100;
    alerts += bishfpm_add_event(e, "g", ts, burst, 3, NULL, NULL);
  }
  assert(alerts >= 1);
  bishfpm_free(e);

  /* reclaimed unrelated prefix must not contaminate surviving or new prefixes,
   * while returning items of the reclaimed prefix still inherit its baseline */
  {
    bishfpm_config_t ic;
    bishfpm_config_default(&ic);
    ic.ewma_half_life_ms = 5000.0;
    ic.baseline_half_life_ms = 60000.0;
    ic.max_facets_per_group = 4; /* facet 0 + 3 prefixed slots (full) */
    ic.item_rate_threshold = 2.0;
    ic.min_pattern_rate = 3.0;
    ic.promotion_fraction = 0.15;
    ic.trigger_cooldown_ms = 0;
    bishfpm_t *ie = bishfpm_create(&ic);
    assert(ie != NULL);
    /* seed temp=old (slow ~36) alongside surviving asn= and route= */
    for (int i = 0; i < 40; i++) {
      const char *ev[] = {"temp=old", "asn=AS1", "route=/home"};
      assert(bishfpm_add_event(ie, "g", (uint64_t)i * 400, ev, 3, NULL, NULL) ==
             0);
    }
    /* keep asn=/route= high (fast ~36, slow ~125) while temp= decays to
     * fast ~2.2, slow ~29 (< cutoff 32) */
    for (int i = 0; i < 50; i++) {
      const char *ev[] = {"asn=AS1", "route=/home"};
      assert(bishfpm_add_event_weighted(ie, "g", 16000 + (uint64_t)i * 400, ev,
                                        2, 2, NULL, NULL) == 0);
    }
    assert(bishfpm_group_rate(ie, "g", 36000) > 32.0);
    assert(bishfpm_item_rate(ie, "g", "temp=old", 36000) < 10.0);
    assert(bishfpm_prune(ie, 36000, 32.0) == 0);

    /* brand-new 4th prefix new_sig= can only fit if temp= was actually
     * reclaimed; neither surviving asn=/route= nor brand-new new_sig= may
     * inherit temp='s reclaimed baseline (~29) */
    capture_t cap = {0};
    cap.expected = "asn=AS_NEW\037new_sig=burst\037route=/new";
    for (int i = 0; i < 14; i++) {
      const char *ev[] = {"asn=AS_NEW", "route=/new", "new_sig=burst"};
      assert(bishfpm_add_event(ie, "g", 36400 + (uint64_t)i * 100, ev, 3,
                               capture_cb, &cap) >= 0);
    }
    assert(bishfpm_item_rate(ie, "g", "new_sig=burst", 37800) > 5.0);
    assert(cap.exact_match >= 1);
    bishfpm_free(ie);
  }

  /* returning reclaimed prefix inherits its own reclaimed slow baseline */
  {
    bishfpm_config_t rc;
    bishfpm_config_default(&rc);
    rc.ewma_half_life_ms = 5000.0;
    rc.baseline_half_life_ms = 60000.0;
    rc.max_facets_per_group = 4;
    rc.item_rate_threshold = 2.0;
    rc.min_pattern_rate = 2.0;
    rc.promotion_fraction = 0.15;
    rc.trigger_cooldown_ms = 0;
    bishfpm_t *re = bishfpm_create(&rc);
    assert(re != NULL);
    for (int i = 0; i < 40; i++) {
      const char *ev[] = {"t0=old", "t1=old", "asn=AS1"};
      assert(bishfpm_add_event(re, "g", (uint64_t)i * 400, ev, 3, NULL, NULL) ==
             0);
    }
    for (int i = 0; i < 50; i++) {
      const char *ev[] = {"asn=AS1"};
      assert(bishfpm_add_event_weighted(re, "g", 16000 + (uint64_t)i * 400, ev,
                                        1, 2, NULL, NULL) == 0);
    }
    assert(bishfpm_prune(re, 36000, 32.0) == 0);
    /* t0=/t1= were reclaimed with slow ~29 each; returning 14 times stays below
     * their inherited baseline share (~25%) while an unfixed build fires its
     * first false alert on the 9th event */
    int false_alerts = 0;
    for (int i = 0; i < 14; i++) {
      const char *ev[] = {"t0=old", "t1=old", "asn=AS1"};
      false_alerts += bishfpm_add_event(re, "g", 36400 + (uint64_t)i * 100, ev,
                                        3, NULL, NULL);
    }
    assert(bishfpm_item_rate(re, "g", "t0=old", 37800) > 5.0);
    assert(false_alerts == 0);
    bishfpm_free(re);
  }

  /* pruning > 32 prefixes must spill excess reclaimed baselines rather than
   * dropping them and advancing burst alerts when those prefixes return */
  {
    bishfpm_config_t mc;
    bishfpm_config_default(&mc);
    mc.ewma_half_life_ms = 5000.0;
    mc.baseline_half_life_ms = 60000.0;
    mc.max_facets_per_group = 64;
    mc.item_rate_threshold = 2.0;
    mc.min_pattern_rate = 2.0;
    mc.promotion_fraction = 0.15;
    mc.trigger_cooldown_ms = 0;
    bishfpm_t *me = bishfpm_create(&mc);
    assert(me != NULL);
    char pitems[40][16];
    const char *seed_ev[41];
    for (int p = 0; p < 40; p++) {
      snprintf(pitems[p], sizeof(pitems[p]), "p%02d=old", p);
      seed_ev[p] = pitems[p];
    }
    seed_ev[40] = "asn=AS1";
    /* give p00/p01 slightly lower slow counts (34) than p02..p39 (40) so the
     * 38 stronger prefixes occupy all 32 exact reclaimed slots and force
     * p00/p01 into the spill max-sketch */
    for (int i = 0; i < 34; i++) {
      assert(bishfpm_add_event(me, "g", (uint64_t)i * 400, seed_ev, 41, NULL,
                               NULL) == 0);
    }
    for (int i = 34; i < 40; i++) {
      assert(bishfpm_add_event(me, "g", (uint64_t)i * 400, seed_ev + 2, 39,
                               NULL, NULL) == 0);
    }
    for (int i = 0; i < 50; i++) {
      const char *ev[] = {"asn=AS1"};
      assert(bishfpm_add_event_weighted(me, "g", 16000 + (uint64_t)i * 400, ev,
                                        1, 2, NULL, NULL) == 0);
    }
    assert(bishfpm_prune(me, 36000, 32.0) == 0);
    /* returning p00/p01 14 times must stay suppressed by their spilled slow
     * baseline instead of firing false burst alerts */
    int false_alerts = 0;
    for (int i = 0; i < 14; i++) {
      const char *ev[] = {"p00=old", "p01=old", "asn=AS1"};
      false_alerts += bishfpm_add_event(me, "g", 36400 + (uint64_t)i * 100, ev,
                                        3, NULL, NULL);
    }
    assert(bishfpm_item_rate(me, "g", "p00=old", 37800) > 5.0);
    assert(false_alerts == 0);
    bishfpm_free(me);
  }

  /* already-active surviving facets must never inherit baselines from future
   * unrelated spills into reclaimed_spill even when the spill sketch is dense
   */
  {
    bishfpm_config_t ac;
    bishfpm_config_default(&ac);
    ac.ewma_half_life_ms = 5000.0;
    ac.baseline_half_life_ms = 20000.0;
    ac.max_facets_per_group = 64;
    ac.item_rate_threshold = 2.0;
    ac.min_pattern_rate = 3.0;
    ac.promotion_fraction = 0.15;
    ac.trigger_cooldown_ms = 0;
    bishfpm_t *ae = bishfpm_create(&ac);
    assert(ae != NULL);
    /* saturate all 3x64 spill cells across 5 rounds of 60 ephemeral prefixes
     * (300 spilled prefixes total) while keeping asn= and route= alive */
    uint64_t ts = 0;
    for (int round = 0; round < 5; round++) {
      char eitems[60][20];
      const char *ev[62];
      for (int p = 0; p < 60; p++) {
        snprintf(eitems[p], sizeof(eitems[p]), "e%d_%02d=old", round, p);
        ev[p] = eitems[p];
      }
      ev[60] = "asn=AS1";
      ev[61] = "route=/home";
      for (int i = 0; i < 40; i++) {
        assert(bishfpm_add_event(ae, "g", ts, ev, 62, NULL, NULL) >= 0);
        ts += 400;
      }
      for (int i = 0; i < 50; i++) {
        const char *keep[] = {"asn=AS1", "route=/home"};
        assert(bishfpm_add_event_weighted(ae, "g", ts, keep, 2, 2, NULL,
                                          NULL) == 0);
        ts += 400;
      }
      assert(bishfpm_prune(ae, ts, 32.0) == 0);
    }
    /* brand-new items in never-reclaimed surviving facets asn= and route= must
     * trigger promptly within 10 events instead of being delayed by dense
     * unrelated spill bounds */
    capture_t cap = {0};
    cap.expected = "asn=AS_NEW\037route=/new";
    for (int i = 0; i < 10; i++) {
      const char *burst[] = {"asn=AS_NEW", "route=/new"};
      assert(bishfpm_add_event(ae, "g", ts + (uint64_t)i * 100, burst, 2,
                               capture_cb, &cap) >= 0);
    }
    assert(cap.exact_match >= 1);
    bishfpm_free(ae);
  }

  /* pruned slow baseline must carry into intervening sketch misses on a full
   * facet and still prevent false alerts once k0/k1 cross minimum into heap */
  {
    bishfpm_config_t sc;
    bishfpm_config_default(&sc);
    sc.ewma_half_life_ms = 5000.0;
    sc.baseline_half_life_ms = 60000.0;
    sc.facet_delimiter = '\0';
    sc.max_facets_per_group = 1;
    sc.facet_capacity = 2; /* full with h0, h1 so returning items hit sketch */
    sc.item_rate_threshold = 1.0;
    sc.min_pattern_rate = 1.0;
    sc.promotion_fraction = 0.15;
    sc.trigger_cooldown_ms = 0;
    bishfpm_t *se = bishfpm_create(&sc);
    assert(se != NULL);
    const char *heavy[] = {"h0", "h1"};
    const char *steady[] = {"k0", "k1"};
    for (int i = 0; i < 100; i++) {
      assert(bishfpm_add_event(se, "g", (uint64_t)i * 400, heavy, 2, NULL,
                               NULL) == 0);
    }
    for (int i = 0; i < 10; i++) {
      assert(bishfpm_add_event(se, "g", 40000 + (uint64_t)i * 400, steady, 2,
                               NULL, NULL) == 0);
    }
    /* prune k0/k1 sketch cell (fast ~8.2, slow ~9.77 < 9.9) into
     * pruned_slow_bound while h0, h1 (~10.05) stay resident and keep facet full
     */
    assert(bishfpm_prune(se, 44000, 9.9) == 0);
    assert(bishfpm_item_rate(se, "g", "h0", 44000) >= 9.9);
    assert(bishfpm_item_rate(se, "g", "k0", 44000) == 0.0);
    /* return steady 14 times: first ~7 hit sketch misses (accumulating on top
     * of pruned_slow_bound), then cross minimum into heap; without carrying
     * pruned_slow_bound through sketch misses a false alert fires at i=12 */
    int false_alerts = 0;
    for (int i = 0; i < 14; i++) {
      false_alerts += bishfpm_add_event(se, "g", 44400 + (uint64_t)i * 400,
                                        steady, 2, NULL, NULL);
    }
    assert(bishfpm_item_rate(se, "g", "k0", 49600) > 0.0);
    assert(false_alerts == 0);
    bishfpm_free(se);
  }
}

/* engine opt-in applies equally to built-in certified and evidence stores;
 * ordinary intersections continue to accumulate with inheritance disabled */
static void test_genitor_opt_in(void) {
  const backend_kind_t backends[] = {BACKEND_SS, BACKEND_FSS, BACKEND_USS,
                                     BACKEND_WS};
  for (size_t bi = 0; bi < sizeof(backends) / sizeof(backends[0]); bi++) {
    for (int enabled = 0; enabled < 2; enabled++) {
      bishfpm_config_t c;
      bishfpm_config_default(&c);
      assert(!c.enable_genitor_inheritance);
      c.enable_genitor_inheritance = enabled;
      c.ewma_half_life_ms = 1000.0;
      c.surge_mode = BISHFPM_SURGE_NONE;
      c.item_rate_threshold = 0;
      c.min_pattern_rate = 5;
      c.promotion_fraction = 0;
      c.closure_ratio = 0;
      c.subsumption_ratio = 0;
      c.trigger_cooldown_ms = 0;
      c.max_groups = 1;
      bishfpm_t *e =
          create_backend(backends[bi], &c, BISHFPM_MEMORY_CONSERVATIVE);
      assert(e);
      capture_t cap = {0};
      if (backends[bi] == BACKEND_SS || backends[bi] == BACKEND_FSS)
        cap.check_bounds = e;
      cap.expected = "a\037b\037c";
      const char *tags[] = {"x1", "x2", "x3", "x4", "x5"};
      for (int i = 0; i < 5; i++) {
        const char *ev[] = {"a", "b", "c", tags[i]};
        assert(bishfpm_add_event(e, "g", 1000, ev, 4, capture_cb, &cap) >= 0);
      }
      assert(cap.exact_match == enabled);
      if (enabled) {
        assert(fabs(cap.last_exact_rate - 5) < 1e-6);
        assert(fabs(cap.last_store_rate - 4) < 1e-6);
      }
      const char *core[] = {"a", "b", "c"};
      assert(bishfpm_add_event_weighted(e, "g", 2000, core, 3, 5, capture_cb,
                                        &cap) >= 0);
      assert(cap.exact_match == 1 + enabled);
      assert(fabs(cap.last_store_rate - 7) < 1e-6);
      assert(fabs(cap.last_inherited - (enabled ? 0.5 : 0)) < 1e-6);
      bishfpm_count_bounds_t b;
      assert(bishfpm_pattern_bounds(e, "g", cap.expected, 2000, &b));
      if (cap.check_bounds) {
        assert(b.known && fabs(b.lower - cap.last_store_rate) < 1e-6);
        assert(fabs(b.upper - cap.last_exact_upper) < 1e-6);
      } else {
        assert(!b.known && isinf(cap.last_exact_upper));
      }
      bishfpm_free(e);
    }
  }
}

/* at equal overlap the budget goes to the highest store support. counting
 * the 10 inherited occurrences would incorrectly move AB ahead of DE */
static void test_genitor_candidate_priority(void) {
  for (int enabled = 0; enabled < 2; enabled++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = enabled;
    c.max_intersections_per_event = 1;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e);
    const char *abc[] = {"a", "b", "c"};
    const char *ab[] = {"a", "b"};
    const char *de[] = {"d", "e"};
    const char *abde[] = {"a", "b", "d", "e"};
    assert(bishfpm_add_event_weighted(e, "g", 0, abc, 3, 10, NULL, NULL) >= 0);
    assert(bishfpm_add_event_weighted(e, "g", 0, ab, 2, 2, NULL, NULL) >= 0);
    assert(bishfpm_add_event_weighted(e, "g", 0, de, 2, 11, NULL, NULL) >= 0);
    assert(bishfpm_add_event(e, "g", 0, abde, 4, NULL, NULL) >= 0);
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(e, "g", "a\037b", 0, &b));
    assert(b.known && b.lower == 2 && b.upper == 2);
    assert(bishfpm_pattern_bounds(e, "g", "d\037e", 0, &b));
    assert(b.known && b.lower == 12 && b.upper == 12);
    bishfpm_free(e);

    /* ABC leaves the store but still owns slot 0. a parent-only lookup
     * while admitting AB must not free that slot and put AB ahead of DE
     * when they tie for the sole intersection on the next event */
    bishfpm_store_descriptor_t desc = make_mock_desc();
    desc.capabilities |= BISHFPM_STORE_GENITOR_INHERITANCE;
    mock_store_t mock = {.ghost = "a\037b\037c"};
    mock_store_t *mp = &mock;
    e = bishfpm_create_with_store(&c, NULL, &desc, &mp, sizeof(mp));
    assert(e);
    assert(bishfpm_add_event(e, "g", 0, abc, 3, NULL, NULL) >= 0);
    assert(bishfpm_add_event(e, "g", 0, de, 2, NULL, NULL) >= 0);
    mock.hide_ghost = 1;
    assert(bishfpm_add_event(e, "g", 0, ab, 2, NULL, NULL) >= 0);
    assert(bishfpm_add_event(e, "g", 0, abde, 4, NULL, NULL) >= 0);
    assert(bishfpm_pattern_bounds(e, "g", "d\037e", 0, &b));
    assert(b.known && b.lower == 2 && b.upper == 2);
    bishfpm_free(e);
  }
}

/* genitor lower-bound inheritance: separated from certified bounds, comparable
 * closure suppression, parent identity preservation, full parent collection at
 * max_intersections_per_event, and minimum-order root inheritance */
static void test_genitor_inheritance(void) {
  /* 1) rotating noise: 5 events alert right on the 5th event (SS and FSS)
   * while certified pattern_bounds stays pure evaluated-candidate count (4.0)
   */
  for (int use_fss = 0; use_fss < 2; use_fss++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_options_t o = {use_fss ? BISHFPM_STORE_FSS : BISHFPM_STORE_SS,
                           use_fss ? 64U : 0U, BISHFPM_MEMORY_CONSERVATIVE};
    bishfpm_t *e = bishfpm_create_with_options(&c, &o);
    assert(e != NULL);
    capture_t cap = {0};
    cap.expected = "a\037b\037c";
    const char *tags[] = {"x1", "x2", "x3", "x4", "x5"};
    for (int i = 0; i < 4; i++) {
      const char *ev[] = {"a", "b", "c", tags[i]};
      assert(bishfpm_add_event(e, "g", 1000, ev, 4, capture_cb, &cap) == 0);
    }
    const char *ev5[] = {"a", "b", "c", tags[4]};
    assert(bishfpm_add_event(e, "g", 1000, ev5, 4, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1);
    assert(fabs(cap.last_exact_rate - 5.0) < 1e-6);
    assert(fabs(cap.last_store_rate - 4.0) < 1e-6);
    assert(fabs(cap.last_inherited - 1.0) < 1e-6);
    assert(fabs(cap.last_exact_upper - 4.0) < 1e-6 &&
           cap.last_exact_error == 0.0);
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(e, "g", "a\037b\037c", 1000, &b) && b.known &&
           b.resident && fabs(b.lower - 4.0) < 1e-6 &&
           fabs(b.upper - 4.0) < 1e-6);
    bishfpm_free(e);
  }

  /* 2) mid-burst field shift + 1-off glitch suppression (SS and FSS) */
  const backend_kind_t shift_backends[] = {BACKEND_SS, BACKEND_FSS};
  for (size_t bi = 0; bi < sizeof(shift_backends) / sizeof(shift_backends[0]);
       bi++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e =
        create_backend(shift_backends[bi], &c, BISHFPM_MEMORY_CONSERVATIVE);
    assert(e != NULL);
    const char *v1[] = {"a", "b", "c", "x1"};
    const char *v2[] = {"a", "b", "c", "x2"};
    int v1_alerts = 0;
    for (int i = 0; i < 10; i++)
      v1_alerts += bishfpm_add_event(e, "g", 1000, v1, 4, NULL, NULL);
    assert(v1_alerts == 1);
    /* 1st event of v2: {a,b,c} inherits 10 -> effective 11, suppressed by live
     * genitor v1 (10 >= 0.9*11 = 9.9); certified store count stays 1.0 */
    capture_t cap = {0};
    cap.expected = "a\037b\037c";
    assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 0);
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(e, "g", "a\037b\037c", 1000, &b) && b.known &&
           b.resident && fabs(b.lower - 1.0) < 1e-6 &&
           fabs(b.upper - 1.0) < 1e-6);
    /* 2nd event of v2: {a,b,c} reaches effective 12 (10 < 0.9*12) and fires */
    assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1);
    assert(fabs(cap.last_exact_rate - 12.0) < 1e-6);
    assert(fabs(cap.last_exact_upper - cap.last_store_rate) < 1e-6);
    assert(bishfpm_pattern_bounds(e, "g", "a\037b\037c", 1000, &b) && b.known &&
           b.resident && fabs(b.lower - 2.0) < 1e-6 &&
           fabs(b.upper - 2.0) < 1e-6);
    bishfpm_free(e);
  }

  /* 3) strict-subset root E < R even at e_count == min_itemset_order, including
   * resident follow-up closure check on event 2 of 20-event parent */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_itemset_order = 2;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *abc[] = {"a", "b", "c"};
    const char *ab[] = {"a", "b"};
    for (int i = 0; i < 20; i++)
      assert(bishfpm_add_event(e, "g", 1000, abc, 3, NULL, NULL) >= 0);
    capture_t cap = {0};
    cap.expected = "a\037b";
    /* 1st and 2nd {a,b}: effective 21 and 22, both closed by live 20 */
    assert(bishfpm_add_event(e, "g", 1000, ab, 2, capture_cb, &cap) == 0);
    assert(bishfpm_add_event(e, "g", 1000, ab, 2, capture_cb, &cap) == 0);
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(e, "g", "a\037b", 1000, &b) && b.known &&
           b.resident && fabs(b.lower - 2.0) < 1e-6);
    /* 3rd {a,b} reaches effective 23 (20 < 0.9*23) and fires immediately */
    assert(bishfpm_add_event(e, "g", 1000, ab, 2, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1);
    assert(fabs(cap.last_exact_rate - 23.0) < 1e-6);
    bishfpm_free(e);
  }

  /* 4) genitor below support bar does not suppress, and resident patterns never
   * double-count their genitor on subsequent events */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.trigger_cooldown_ms = 0;
    c.max_groups = 1;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *v1[] = {"a", "b", "c", "x1"};
    const char *v2[] = {"a", "b", "c", "x2"};
    const char *v3[] = {"a", "b", "c", "x3"};
    for (int i = 0; i < 4; i++)
      assert(bishfpm_add_event(e, "g", 1000, v1, 4, NULL, NULL) == 0);
    capture_t cap = {0};
    cap.expected = "a\037b\037c";
    assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1 && fabs(cap.last_exact_rate - 5.0) < 1e-6);
    /* v3 increments already-resident {a,b,c} by +1 only (6.0, not 10.0) */
    assert(bishfpm_add_event(e, "g", 1000, v3, 4, capture_cb, &cap) == 1);
    assert(cap.exact_match == 2 && fabs(cap.last_exact_rate - 6.0) < 1e-6);
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(e, "g", "a\037b\037c", 1000, &b) && b.known &&
           b.resident && fabs(b.lower - 2.0) < 1e-6);
    bishfpm_free(e);
  }

  /* 5) genitor closure only runs with comparable support:
   * 5a) plugins without GENITOR_INHERITANCE (HeavyKeeper)
   *     retain their v2 contract and must not suppress post-shift alerts
   *     against an incomparable parent count */
  const backend_kind_t non_genitor[] = {BACKEND_HK};
  for (size_t bi = 0; bi < sizeof(non_genitor) / sizeof(non_genitor[0]); bi++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e =
        create_backend(non_genitor[bi], &c, BISHFPM_MEMORY_CONSERVATIVE);
    assert(e != NULL);
    const char *v1[] = {"a", "b", "c", "x1"};
    for (int i = 0; i < 20; i++)
      assert(bishfpm_add_event(e, "g", 1000, v1, 4, NULL, NULL) >= 0);
    capture_t cap = {0};
    cap.expected = "a\037b\037c";
    const char *tags[] = {"y1", "y2", "y3", "y4", "y5", "y6"};
    for (int i = 0; i < 6; i++) {
      const char *ev[] = {"a", "b", "c", tags[i]};
      assert(bishfpm_add_event(e, "g", 1000, ev, 4, capture_cb, &cap) >= 0);
    }
    assert(cap.exact_match == 1);
    bishfpm_free(e);
  }

  /* 5b) already-resident subset without inherited support must not be
   * suppressed by an incomparable larger genitor */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.intersection_capacity = 2;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *abc[] = {"a", "b", "c"};
    const char *d1[] = {"d1", "d2"};
    const char *e1[] = {"e1", "e2"};
    const char *v1[] = {"a", "b", "c", "x1"};
    /* admit {a,b,c} in store (count=1), then evict it from the 2-slot
     * intersect index while it remains resident in store */
    assert(bishfpm_add_event(e, "g", 1000, abc, 3, NULL, NULL) == 0);
    assert(bishfpm_add_event_weighted(e, "g", 1000, d1, 2, 50, NULL, NULL) >=
           0);
    assert(bishfpm_add_event_weighted(e, "g", 1000, e1, 2, 50, NULL, NULL) >=
           0);
    /* grow {a,b,c,x1} to 60 so it occupies an intersect slot while {a,b,c}
     * stays at certified count 1 without inherited support */
    assert(bishfpm_add_event_weighted(e, "g", 1000, v1, 4, 60, NULL, NULL) >=
           0);
    capture_t cap = {0};
    cap.expected = "a\037b\037c";
    const char *tags[] = {"y1", "y2", "y3", "y4"};
    for (int i = 0; i < 4; i++) {
      const char *ev[] = {"a", "b", "c", tags[i]};
      assert(bishfpm_add_event(e, "g", 1000, ev, 4, capture_cb, &cap) >= 0);
    }
    /* {a,b,c} reaches certified 5.0 (< 60.0) and must alert */
    assert(cap.exact_match == 1);
    assert(fabs(cap.last_exact_rate - 5.0) < 1e-6);
    bishfpm_free(e);
  }

  /* 6) parent identity survives pass-1 intersect_upsert eviction when
   * intersection_capacity is tiny (parent still resident in store) */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.intersection_capacity = 2;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *v1[] = {"a", "b", "c", "x1"};
    const char *heavy[] = {"p", "q", "r"};
    const char *v2[] = {"a", "b", "c", "x2"};
    for (int i = 0; i < 10; i++)
      assert(bishfpm_add_event(e, "g", 1000, v1, 4, NULL, NULL) >= 0);
    assert(bishfpm_add_event_weighted(e, "g", 1000, heavy, 3, 50, NULL, NULL) >=
           0);
    /* both intersect slots are full (v1=10, heavy=50); upserting v2 + {a,b,c}
     * evicts v1 from intersect_index, yet v1 stays resident in store and must
     * still suppress the 1-off glitch */
    capture_t cap = {0};
    cap.expected = "a\037b\037c";
    assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 0);
    assert(cap.exact_match == 0);
    assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1);
    assert(fabs(cap.last_exact_rate - 12.0) < 1e-6);
    bishfpm_free(e);
  }

  /* 7) parent evidence collection finishes past max_intersections_per_event
   * when an exact-subset hit fills the last candidate slot before a strict
   * superset hit */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.45;
    c.max_intersections_per_event = 1;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *v1[] = {"a", "b", "c", "x1"};
    const char *v2[] = {"a", "b", "c", "x2"};
    for (int i = 0; i < 20; i++)
      assert(bishfpm_add_event(e, "g", 1000, v1, 4, NULL, NULL) >= 0);
    capture_t cap = {0};
    cap.expected = "a\037b\037c";
    /* the core has 21 direct updates plus 20 inherited. its store count
     * sorts ahead of v1=20 and fills the single intersection slot. the
     * later v1 hit must still suppress the core through effective count 44 */
    const char *core[] = {"a", "b", "c"};
    assert(bishfpm_add_event_weighted(e, "g", 1000, core, 3, 21, capture_cb,
                                      &cap) == 0);
    for (int i = 0; i < 3; i++)
      assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 0);
    /* 20 < 0.45 * 45 */
    assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1 && cap.last_store_rate == 25.0);
    assert(cap.last_exact_rate == 45.0);
    bishfpm_free(e);
  }

  /* 8) subsumption compares effective support on both sides so an active
   * subset that alerted with inherited support subsumes weaker supersets */
  {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_itemset_order = 2;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.subsumption_ratio = 0.50;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *v1[] = {"a", "b", "x1"};
    const char *v2[] = {"a", "b", "x2"};
    const char *vy[] = {"a", "b", "y"};
    for (int i = 0; i < 10; i++)
      assert(bishfpm_add_event(e, "g", 1000, v1, 3, NULL, NULL) >= 0);
    /* 2x v2 -> {a,b} alerts at effective 12 (certified 2 + inherited 10) and
     * enters active cooldown */
    capture_t cap = {0};
    cap.expected = "a\037b";
    assert(bishfpm_add_event(e, "g", 1000, v2, 3, capture_cb, &cap) == 0);
    assert(bishfpm_add_event(e, "g", 1000, v2, 3, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1 && fabs(cap.last_exact_rate - 12.0) < 1e-6);
    /* 5x {a,b,y}: reaches 5.0 while {a,b} has certified 7.0 + inherited 10.0 =
     * 17.0; 5.0 >= 0.5*7.0 (would alert with store-only parent_rate), but
     * 5.0 < 0.5*17.0 so {a,b,y} must be subsumed */
    int vy_alerts = 0;
    for (int i = 0; i < 5; i++)
      vy_alerts += bishfpm_add_event(e, "g", 1000, vy, 3, NULL, NULL);
    assert(vy_alerts == 0);
    bishfpm_free(e);
  }

  /* 9) inherited support must not protect a weak store entry from eviction;
   * when capacity retains it, pass 2 uses its current candidate support. */
  for (unsigned capacity = 2; capacity <= 3; capacity++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_itemset_order = 2;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.subsumption_ratio = 0.50;
    c.intersection_capacity = capacity;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *v1[] = {"a", "b", "c", "x1"};
    const char *v2[] = {"a", "b", "c", "x2"};
    const char *dez[] = {"d", "e", "z"};
    const char *abcde[] = {"a", "b", "c", "d", "e"};
    for (int i = 0; i < 10; i++)
      assert(bishfpm_add_event(e, "g", 1000, v1, 4, NULL, NULL) >= 0);
    /* 2x v2 -> {a,b,c} alerts at effective 12 (certified 2 + inherited 10) and
     * enters active cooldown */
    capture_t cap = {0};
    cap.expected = "a\037b\037c";
    assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 0);
    assert(bishfpm_add_event(e, "g", 1000, v2, 4, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1 && fabs(cap.last_exact_rate - 12.0) < 1e-6);
    /* admit {d,e,z}=50; at capacity 2 its store count displaces the
     * weak certified subset, while capacity 3 preserves that subset */
    assert(bishfpm_add_event_weighted(e, "g", 1000, dez, 3, 50, NULL, NULL) >=
           0);
    /* with three slots the active subset remains indexed at certified 2
     * plus inherited 10; this event raises it to 17 and subsumes the root.
     * with two slots, only certified support remains available */
    capture_t cap_sup = {0};
    cap_sup.expected = "a\037b\037c\037d\037e";
    assert(bishfpm_add_event_weighted(e, "g", 1000, abcde, 5, 5, capture_cb,
                                      &cap_sup) >= 0);
    assert(cap_sup.exact_match == (capacity == 2 ? 1 : 0));
    bishfpm_free(e);
  }

  /* 10) active-cooldown subset NOT in cands[] (capped out by
   * max_intersections_per_event) keeps its inherited support in grp->intersect
   * through pass-2 subsumption because intersect_upsert runs after pass 2 */
  for (unsigned capacity = 2; capacity <= 3; capacity++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.enable_genitor_inheritance = true;
    c.ewma_half_life_ms = 1000000.0;
    c.surge_mode = BISHFPM_SURGE_NONE;
    c.item_rate_threshold = 0.0;
    c.min_itemset_order = 2;
    c.min_pattern_rate = 5.0;
    c.promotion_fraction = 0.0;
    c.closure_ratio = 0.90;
    c.subsumption_ratio = 0.50;
    c.intersection_capacity = capacity;
    c.max_intersections_per_event = 1;
    c.trigger_cooldown_ms = 60000;
    c.max_groups = 1;
    bishfpm_t *e = bishfpm_create(&c);
    assert(e != NULL);
    const char *v1[] = {"a", "b", "x1"};
    const char *v2[] = {"a", "b", "x2"};
    const char *cde[] = {"c", "d", "e"};
    const char *abcde[] = {"a", "b", "c", "d", "e"};
    for (int i = 0; i < 10; i++)
      assert(bishfpm_add_event(e, "g", 1000, v1, 3, NULL, NULL) >= 0);
    /* 2x v2 -> {a,b} alerts at effective 12 (certified 2 + inherited 10) and
     * enters active cooldown */
    capture_t cap = {0};
    cap.expected = "a\037b";
    assert(bishfpm_add_event(e, "g", 1000, v2, 3, capture_cb, &cap) == 0);
    assert(bishfpm_add_event(e, "g", 1000, v2, 3, capture_cb, &cap) == 1);
    assert(cap.exact_match == 1 && fabs(cap.last_exact_rate - 12.0) < 1e-6);
    /* a disjoint triple takes the sole intersection slot on the next
     * event. keep it below promotion so it cannot suppress the root */
    assert(bishfpm_add_event_weighted(e, "g", 1000, cde, 3, 4, NULL, NULL) ==
           0);
    capture_t cap_sup = {0};
    cap_sup.expected = "a\037b\037c\037d\037e";
    assert(bishfpm_add_event_weighted(e, "g", 1000, abcde, 5, 5, capture_cb,
                                      &cap_sup) >= 0);
    /* only capacity 3 retains the inherited 10. the capped-out pair has
     * store count 2 in both cases, insufficient to suppress by itself */
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(e, "g", cap.expected, 1000, &b));
    assert(b.known && b.lower == 2.0 && b.upper == 2.0);
    assert(cap_sup.exact_match == (capacity == 2 ? 1 : 0));
    bishfpm_free(e);
  }
}

int main(void) {
  test_36_field_all_backends();
  test_facet_partitioning_and_overflow();
  test_surge_modes();
  test_burst_surge_model();
  test_burst_prune_preserves_baseline();
  test_pass2_uses_live_score();
  test_surge_threshold_monotonicity();
  test_surge_baseline_adaptation();
  test_surge_auto_baseline_equivalence();
  test_surge_with_ciclad_all_backends();
  test_surge_preflight_multigroup_and_contention();
  test_atomic_preflight_rejection();
  test_ciclad_intersection_recovery();
  test_overlapping_simultaneous_bursts();
  test_closure_and_subsumption();
  test_very_wide_patterns_all_backends();
  test_memory_and_pruning();
  test_facet_prefix_recycling();
  test_topk_pool_compaction_and_growth();
  test_cooldown_pool_compaction_and_saturation();
  test_intersect_pool_compaction_and_eviction();
  test_default_memory_footprint();
  test_preflight_facet_collision_and_rollback();
  test_intersect_evicted_ghost_skipped();
  test_late_event_no_false_share_surge();
  test_intersect_single_slot_128_items();
  test_closure_requires_live_residency();
  test_rejected_event_defers_intersect_eviction();
  test_genitor_opt_in();
  test_genitor_candidate_priority();
  test_genitor_inheritance();
  puts("test_wide passed.");
  return 0;
}
