/* wide 36-field benchmark across all five text backends */
#include "bishfpm.h"
#include "bishfpm_heavykeeper.h"
#include "bishfpm_lowlevel.h"
#include "bishfpm_uss.h"
#include "bishfpm_wavingsketch.h"
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { EVENTS = 20000, FIELDS = 36 };

static double seconds(void) {
  struct timespec t;
  assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

typedef struct {
  int total_alerts;
  int burst9_detected;
  int steady_leaked;
  int noise_leaked;
  const char *expected;
} bench_obs_t;

static void on_alert(const char *grp, const bishfpm_trigger_t *t, void *ud) {
  (void)grp;
  bench_obs_t *obs = ud;
  obs->total_alerts++;
  if (strcmp(t->pattern, obs->expected) == 0)
    obs->burst9_detected = 1;
  if (strstr(t->pattern, "env=prod") || strstr(t->pattern, "region=us-east") ||
      strstr(t->pattern, "method=POST") || strstr(t->pattern, "tier=web"))
    obs->steady_leaked++;
  if (strstr(t->pattern, "noise_"))
    obs->noise_leaked++;
}

static bishfpm_t *make_engine(int kind, const bishfpm_config_t *c) {
  if (kind == 0 || kind == 1) {
    bishfpm_options_t o;
    bishfpm_options_default(&o);
    o.store = kind == 1 ? BISHFPM_STORE_FSS : BISHFPM_STORE_SS;
    o.sketch_width = kind == 1 ? c->topk_k * 4 : 0;
    o.memory_mode = BISHFPM_MEMORY_DYNAMIC;
    return bishfpm_create_with_options(c, &o);
  }
  bishfpm_store_engine_options_t so;
  bishfpm_store_engine_options_default(&so);
  so.memory_mode = BISHFPM_MEMORY_DYNAMIC;
  so.notification_capacity = c->topk_k;
  if (kind == 2) {
    bishfpm_heavykeeper_options_t hk;
    bishfpm_heavykeeper_options_default(&hk);
    hk.capacity = c->topk_k;
    hk.width = c->topk_k * 4;
    return bishfpm_create_with_store(c, &so, &bishfpm_heavykeeper_store, &hk,
                                     sizeof(hk));
  }
  if (kind == 3) {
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
  ws.buckets = c->topk_k / 4;
  return bishfpm_create_with_store(c, &so, &bishfpm_wavingsketch_store, &ws,
                                   sizeof(ws));
}

int main(void) {
  static const char *names[5] = {"ss", "fss", "heavykeeper", "uss",
                                 "wavingsketch"};
  char expected[512];
  size_t pos = 0;
  for (int i = 4; i <= 12; i++) {
    if (pos)
      expected[pos++] = BISHFPM_ITEM_DELIM;
    pos += (size_t)snprintf(expected + pos, sizeof(expected) - pos,
                            "f%02d=burst", i);
  }
  expected[pos] = '\0';

  printf("backend,events,events_per_sec,burst9_detected,steady_leaked,"
         "noise_leaked,rejected,alerts,peak_bytes\n");

  for (int kind = 0; kind < 5; kind++) {
    bishfpm_config_t c;
    bishfpm_config_default(&c);
    c.ewma_half_life_ms = 5000.0;
    c.baseline_half_life_ms = 60000.0;
    c.surge_mode = BISHFPM_SURGE_BURST;
    c.item_rate_threshold = 3.0;
    c.item_share_threshold = 0.05;
    c.min_pattern_rate = 10.0;
    c.promotion_fraction = 0.05;
    c.min_itemset_order = 2;
    c.max_itemset_order = 128;
    c.topk_k = 64;
    c.max_facets_per_group = 64;
    c.facet_capacity = 32;
    c.intersection_capacity = 64;
    c.max_intersections_per_event = 16;
    c.closure_ratio = 0.90;
    c.trigger_cooldown_ms = 60000;
    c.hash_seed = 42;

    bishfpm_t *e = make_engine(kind, &c);
    assert(e != NULL);

    bench_obs_t obs = {0};
    obs.expected = expected;
    char buf[FIELDS][48];
    const char *items[FIELDS];
    uint64_t rng = 12345;

    double start = seconds();
    for (int step = 0; step < EVENTS; step++) {
      uint64_t ts = (uint64_t)step * 10;
      snprintf(buf[0], sizeof(buf[0]), "env=prod");
      snprintf(buf[1], sizeof(buf[1]), "region=us-east");
      snprintf(buf[2], sizeof(buf[2]), "method=POST");
      snprintf(buf[3], sizeof(buf[3]), "tier=web");

      int in_burst = (step >= 8000 && step < 14000);
      if (in_burst) {
        for (int f = 4; f <= 12; f++)
          snprintf(buf[f], sizeof(buf[f]), "f%02d=burst", f);
        /* sporadic 10th hot field tests CICLAD intersection recovery */
        snprintf(buf[13], sizeof(buf[13]), "extra=%s", (step & 1) ? "a" : "b");
      } else {
        for (int f = 4; f <= 12; f++) {
          uint64_t r = bishfpm_splitmix64(&rng) % 20;
          snprintf(buf[f], sizeof(buf[f]), "f%02d=bg%02llu", f,
                   (unsigned long long)r);
        }
        snprintf(buf[13], sizeof(buf[13]), "extra=noise_%d", step);
      }
      for (int f = 14; f < FIELDS; f++)
        snprintf(buf[f], sizeof(buf[f]), "f%02d=noise_%d_%d", f, step, f);
      for (int f = 0; f < FIELDS; f++)
        items[f] = buf[f];

      int rc =
          bishfpm_add_event(e, "wide_svc", ts, items, FIELDS, on_alert, &obs);
      assert(rc >= 0);
    }
    double elapsed = seconds() - start;

    bishfpm_stats_t st;
    bishfpm_memory_stats_t mem;
    bishfpm_get_stats(e, &st);
    bishfpm_get_memory_stats(e, &mem);
    assert(st.events_rejected == 0);
    assert(obs.burst9_detected == 1);
    assert(obs.steady_leaked == 0);
    assert(obs.noise_leaked == 0);

    printf("%s,%d,%.0f,%d,%d,%d,%llu,%d,%zu\n", names[kind], EVENTS,
           (double)EVENTS / elapsed, obs.burst9_detected, obs.steady_leaked,
           obs.noise_leaked, (unsigned long long)st.events_rejected,
           obs.total_alerts, mem.peak_bytes);
    bishfpm_free(e);
  }
  return 0;
}
