/* paired, labeled bursts with the default stage 1 gates and real time decay */
#include "bishfpm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { START_MS = 100000, TRIALS = 60, MAX_EVENTS = 96, MAX_ITEMS = 9 };
enum workload {
  SHORT_SHIFT,
  LONG_SHIFT,
  ROTATION,
  OVERLAP,
  OVERLAP_SUBSUMPTION
};

typedef struct {
  uint64_t first, core;
  unsigned matching, other;
} burst_t;

typedef struct {
  unsigned detected, exact, redundant, other, events;
  uint64_t candidates;
  double first_ms, core_ms, seconds;
} result_t;

static void observe(const char *group, const bishfpm_trigger_t *t, void *data) {
  (void)group;
  burst_t *b = data;
  /* all variable fields sort after the three planted items */
  const char core[] = "a\037b\037c";
  const size_t n = sizeof(core) - 1;
  if (strncmp(t->pattern, core, n) ||
      (t->pattern[n] && t->pattern[n] != '\037')) {
    b->other++;
    return;
  }
  if (b->matching++ == 0)
    b->first = t->timestamp;
  if (!t->pattern[n] && !b->core)
    b->core = t->timestamp;
}

static double seconds(void) {
  struct timespec t;
  assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

static void replay(enum workload workload, unsigned trial,
                   bishfpm_store_t store, int enabled, result_t *out) {
  bishfpm_config_t cfg;
  bishfpm_config_default(&cfg);
  cfg.enable_genitor_inheritance = enabled;
  if (workload == OVERLAP_SUBSUMPTION)
    cfg.subsumption_ratio = 0.85;
  bishfpm_options_t options;
  bishfpm_options_default(&options);
  options.store = store;
  if (store == BISHFPM_STORE_FSS)
    options.sketch_width = 4 * cfg.topk_k;
  bishfpm_t *engine = bishfpm_create_with_options(&cfg, &options);
  assert(engine);

  /* warm the baseline independently before timing each burst */
  const char *bg[] = {"background"};
  for (unsigned i = 0; i < 100; i++)
    assert(bishfpm_add_event(engine, "g", i * 1000, bg, 1, NULL, NULL) == 0);

  static const char *const variants[] = {"x=0", "x=1", "x=2", "x=3",
                                         "x=4", "x=5", "x=6", "x=7"};
  static const char *const binary[][2] = {{"u=0", "u=1"}, {"v=0", "v=1"},
                                          {"w=0", "w=1"}, {"x=0", "x=1"},
                                          {"y=0", "y=1"}, {"z=0", "z=1"}};
  int overlap = workload == OVERLAP || workload == OVERLAP_SUBSUMPTION;
  unsigned count = overlap                  ? MAX_EVENTS
                   : workload == LONG_SHIFT ? 60
                                            : 11 + trial % 5;
  unsigned shift = workload == LONG_SHIFT ? 11 + trial % 30 : 8 + trial / 5 % 3;
  unsigned interval = overlap ? 40 : 80 + 10 * (trial / 15);
  unsigned width = overlap ? MAX_ITEMS : 4;
  const char *events[MAX_EVENTS][MAX_ITEMS];
  for (unsigned i = 0; i < count; i++) {
    events[i][0] = "a";
    events[i][1] = "b";
    events[i][2] = "c";
    if (overlap) {
      /* six changing fields exercise the per-event intersection cap */
      for (unsigned j = 0; j < 6; j++)
        events[i][3 + j] = binary[j][((i + trial) >> j) & 1];
    } else {
      events[i][3] = variants[workload == ROTATION ? i % 8 : i >= shift];
    }
  }
  burst_t b = {0};
  double start = seconds();
  for (unsigned i = 0; i < count; i++)
    assert(bishfpm_add_event(engine, "g", START_MS + i * interval, events[i],
                             width, observe, &b) >= 0);
  out->seconds += seconds() - start;
  out->events += count;
  bishfpm_stats_t stats;
  bishfpm_get_stats(engine, &stats);
  out->candidates += stats.candidates_evaluated;
  if (b.matching) {
    out->detected++;
    out->first_ms += b.first - START_MS;
    out->redundant += b.matching - 1;
  }
  if (b.core) {
    out->exact++;
    out->core_ms += b.core - START_MS;
  }
  out->other += b.other;
  bishfpm_free(engine);
}

int main(void) {
  static const char *const names[] = {"short_shift", "long_shift", "rotation",
                                      "overlap", "overlap_subsumption"};
  puts("store,workload,inheritance,bursts,recall,mean_first_ms,core_recall,"
       "mean_core_ms,redundant_alerts,other_alerts,events,candidates,events_"
       "per_second");
  for (int store = BISHFPM_STORE_SS; store <= BISHFPM_STORE_FSS; store++) {
    for (int w = SHORT_SHIFT; w <= OVERLAP_SUBSUMPTION; w++) {
      result_t results[2] = {0};
      for (unsigned trial = 0; trial < TRIALS; trial++) {
        /* alternate which mode goes first on the identical input */
        for (int i = 0; i < 2; i++) {
          int enabled = (trial + i) % 2;
          replay(w, trial, store, enabled, &results[enabled]);
        }
      }
      for (int enabled = 0; enabled < 2; enabled++) {
        const result_t *r = &results[enabled];
        assert(r->seconds > 0);
        printf("%s,%s,%d,%d,%.4f,%.2f,%.4f,%.2f,%u,%u,%u,%llu,%.0f\n",
               store == BISHFPM_STORE_SS ? "ss" : "fss", names[w], enabled,
               TRIALS, (double)r->detected / TRIALS,
               r->detected ? r->first_ms / r->detected : -1.0,
               (double)r->exact / TRIALS,
               r->exact ? r->core_ms / r->exact : -1.0, r->redundant, r->other,
               r->events, (unsigned long long)r->candidates,
               r->events / r->seconds);
      }
    }
  }
  return 0;
}
