#ifndef BISHFPM_H
#define BISHFPM_H

/*
 * bishfpm - Boundary-Independent Streaming Heuristic Frequent Pattern Mining
 */

#include "bishfpm_limits.h"
#include "bishfpm_version.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BISHFPM_DEFAULT_HALF_LIFE_MS 5000.0
#define BISHFPM_DEFAULT_ITEM_THRESHOLD 5.0
#define BISHFPM_DEFAULT_PROMOTION_FRAC 0.20
#define BISHFPM_DEFAULT_MIN_PATTERN_RATE 5.0
#define BISHFPM_DEFAULT_MIN_ORDER 2
#define BISHFPM_DEFAULT_MAX_ORDER 128
#define BISHFPM_DEFAULT_TOPK_K 64
#define BISHFPM_DEFAULT_COOLDOWN_MS 10000
#define BISHFPM_DEFAULT_ITEM_SHARE_THRESHOLD 0.0
#define BISHFPM_DEFAULT_MIN_LIFT 0.0
#define BISHFPM_DEFAULT_SUBSUMPTION_RATIO 0.0
#define BISHFPM_DEFAULT_CLOSURE_RATIO 0.90
#define BISHFPM_DEFAULT_BASELINE_HALF_LIFE_MS 0.0
#define BISHFPM_DEFAULT_ITEM_SURGE_RATIO 2.0
#define BISHFPM_DEFAULT_FACET_DELIMITER '='
#define BISHFPM_DEFAULT_MAX_FACETS_PER_GROUP 64
#define BISHFPM_DEFAULT_FACET_CAPACITY 32
#define BISHFPM_DEFAULT_INTERSECTION_CAPACITY 128
#define BISHFPM_DEFAULT_MAX_INTERSECTIONS 16
#define BISHFPM_DEFAULT_MAX_GROUPS 32
#define BISHFPM_DEFAULT_HASH_SEED 0

typedef enum {
  BISHFPM_SURGE_BURST = 0,    /* explicit burst mixture s_f >= b + q1*(1-b) */
  BISHFPM_SURGE_SHARE = 1,    /* fast/slow share ratio within group */
  BISHFPM_SURGE_VELOCITY = 2, /* debiased fast/slow item velocity ratio */
  BISHFPM_SURGE_NONE = 3      /* disable surge gating (static thresholds) */
} bishfpm_surge_mode_t;

/* configuration parameters. floating-point fields must be finite.
 * count thresholds, min_lift, baseline_half_life_ms, and item_surge_ratio must
 * be nonnegative; shares, subsumption_ratio, and closure_ratio must be in
 * [0, 1]. when both subsumption_ratio and closure_ratio are positive,
 * subsumption_ratio must not exceed closure_ratio. when min_pattern_rate is
 * positive, item_rate_threshold must not exceed it. in BISHFPM_SURGE_BURST, at
 * least one of promotion_fraction or min_pattern_rate must be positive.
 * baseline_half_life_ms of 0 auto-scales to 10 * ewma_half_life_ms when surge
 * is enabled; positive values must exceed ewma_half_life_ms. in conservative
 * memory mode the configured worst-case payload bound must fit
 * max_memory_bytes. */
typedef struct {
  double ewma_half_life_ms;     /* positive half-life for continuous decay */
  double baseline_half_life_ms; /* slow EWMA half-life (0 = 10x fast) */
  double item_rate_threshold;   /* minimum decayed item count for gating */
  double item_share_threshold;  /* min fraction of group count for item gating
                                   (0.0 to disable) */
  double item_surge_ratio; /* min fast/slow ratio for SHARE/VELOCITY modes (0.0
                              disables those modes; unused in BURST/NONE) */
  bishfpm_surge_mode_t surge_mode; /* burst mixture, share ratio, velocity
                                      ratio, or disabled */
  double promotion_fraction; /* minimum pattern lower-count / group count */
  double min_pattern_rate;   /* minimum decayed pattern lower count */
  double min_lift; /* min statistical lift for combination alert (0.0 to
                      disable) */
  double subsumption_ratio;   /* suppress when candidate lower count < ratio *
                                 active subset lower count (0.0 to disable) */
  double closure_ratio;       /* suppress smaller intersection when superset
                                 lower >= ratio * subset lower (0.0 to disable) */
  uint32_t min_itemset_order; /* 1..max_itemset_order */
  uint32_t max_itemset_order; /* at most BISHFPM_MAX_ITEMSET_ORDER */
  uint32_t topk_k; /* 1..1000000; general-store capacity and cooldown sizing */
  uint64_t trigger_cooldown_ms; /* cooldown before re-triggering same pattern */
  uint32_t max_groups;          /* 1..65536 groups */
  char facet_delimiter;         /* facet prefix delimiter (default '=', 0 = one
                                   facet) */
  uint32_t max_facets_per_group;        /* 1..256 facets per group */
  uint32_t facet_capacity;              /* 1..4096 top-k entries per facet */
  uint32_t intersection_capacity;       /* 0..512 indexed resident patterns */
  uint32_t max_intersections_per_event; /* 0..256 intersections per event */
  uint64_t hash_seed;       /* hash seed for partitioning (0 = default) */
  uint32_t max_event_items; /* input pointer count, default 256, at most 4096 */
  size_t max_memory_bytes;  /* conservative requested-payload budget, default
                               256 MiB */
  /* off by default; independent of ordinary intersection generation. requires
   * SS/FSS or a plugin advertising GENITOR_INHERITANCE. unsupported plugins
   * ignore this option. all consumers must rebuild when public structs grow. */
  bool enable_genitor_inheritance;
} bishfpm_config_t;

/* operational statistics */
typedef struct {
  uint64_t events_total;         /* attempted ingestion calls on this engine */
  uint64_t events_rejected;      /* events rejected */
  uint64_t candidates_evaluated; /* candidate combinations evaluated */
  uint64_t triggers_emitted;     /* eligible notification decisions */
  uint64_t triggers_suppressed;  /* triggers suppressed */
  uint64_t groups_pruned;        /* total groups pruned */
  uint64_t items_pruned;         /* total items pruned */
  uint64_t events_accepted;
  uint64_t events_noop;
  uint64_t budget_rejections;
  uint64_t cooldown_saturation;
  uint64_t callbacks_delivered;
  uint64_t pattern_replacements;
  size_t memory_current_bytes; /* current requested payload, excludes allocator
                                  overhead */
  size_t
      memory_bound_bytes; /* static bound or dynamic cap, includes transients */
  size_t active_groups;   /* current number of tracked groups */
} bishfpm_stats_t;

/* One first-detected reason per rejected call on a non-NULL engine.
 * Separate snapshot keeps the existing bishfpm_stats_t layout unchanged. */
typedef struct {
  uint64_t invalid_input;
  uint64_t reentrant;
  uint64_t event_items_limit;
  uint64_t pattern_length_limit;
  uint64_t candidate_limit;
  uint64_t group_limit;
  uint64_t allocation_failure;
} bishfpm_rejection_stats_t;

/* triggered pattern result */
typedef struct {
  char pattern[BISHFPM_MAX_PATTERN_LEN]; /* canonical serialized pattern string
                                          */
  char formatted[BISHFPM_MAX_PATTERN_LEN]; /* human readable comma-separated
                                              string */
  double pattern_rate;        /* conservative count; heuristic plugins use their
                                 estimate or admission evidence per capability */
  double pattern_upper_bound; /* decayed pattern upper bound */
  double pattern_error;       /* upper minus conservative pattern_rate */
  double group_rate;          /* current decayed group count */
  double rate_fraction;       /* effective_pattern_rate / group_rate */
  double lift;                /* statistical lift of pattern */
  uint32_t item_count;        /* number of items in pattern */
  uint64_t timestamp;         /* effective group time in milliseconds */
  /* additional decayed strict-superset support, separate from store bounds */
  double inherited_lower_bound;
  /* actual support used for promotion, rate_fraction, lift and suppression:
   * pattern_rate + inherited_lower_bound */
  double effective_pattern_rate;
} bishfpm_trigger_t;

/* callback for triggered patterns */
typedef void (*bishfpm_trigger_cb)(const char *group_key,
                                   const bishfpm_trigger_t *trigger,
                                   void *udata);

/* opaque engine structure */
typedef struct bishfpm bishfpm_t;

/* initialize default config */
void bishfpm_config_default(bishfpm_config_t *cfg);

typedef enum {
  BISHFPM_STORE_SS = 0,
  BISHFPM_STORE_FSS = 1 /* experimental general-itemset filtered Space-Saving */
} bishfpm_store_t;
typedef enum {
  BISHFPM_MEMORY_CONSERVATIVE = 0,
  BISHFPM_MEMORY_DYNAMIC = 1
} bishfpm_memory_mode_t;
typedef struct {
  bishfpm_store_t store;
  uint32_t sketch_width; /* FSS: 1..2^24; SS: zero. */
  bishfpm_memory_mode_t memory_mode;
} bishfpm_options_t;
/* Defaults select SS and the existing conservative memory mode. */
void bishfpm_options_default(bishfpm_options_t *);
/* Opt-in options; NULL options preserve the existing constructor behavior.
 * Dynamic mode caps each engine-owned requested allocation, including staging
 * and concurrent old/new buffers, rather than requiring the configured maximum
 * group population to fit at construction. Required reservation denial rejects
 * an event before counts change. Optional cooldown allocation denial retains
 * active protection and can suppress alerts after count acceptance. */
bishfpm_t *bishfpm_create_with_options(const bishfpm_config_t *,
                                       const bishfpm_options_t *);

/* Engine lifecycle. Constructors return NULL for invalid configuration,
 * an excessive payload requirement for the selected memory mode, or allocation
 * failure. Existing constructors use conservative memory mode.
 * bishfpm_create(NULL) uses defaults. */
bishfpm_t *bishfpm_create(const bishfpm_config_t *cfg);

typedef struct {
  double lower, upper;
  int resident;
  int known; /* 0: no certified interval */
} bishfpm_count_bounds_t;
/* returns 1 for a valid query, including absent keys; FSS absence has lower=0,
 * upper=the decayed absent-history bound; invalid queries return 0 */
int bishfpm_pattern_bounds(bishfpm_t *, const char *group, const char *pattern,
                           uint64_t now_ms, bishfpm_count_bounds_t *);

void bishfpm_free(bishfpm_t *engine);

/* Event ingestion: -1 failure (no event mutation), otherwise notification
 * decisions. Zero-weight/empty-item calls are no-ops. See docs/DESIGN.md for
 * timestamp, retry, callback lifetime/reentrancy and synchronization rules. */
int bishfpm_add_event(bishfpm_t *engine, const char *group_key,
                      uint64_t timestamp_ms, const char *const *items,
                      size_t num_items, bishfpm_trigger_cb cb, void *udata);

/* event ingestion with count/weight */
int bishfpm_add_event_weighted(bishfpm_t *engine, const char *group_key,
                               uint64_t timestamp_ms, const char *const *items,
                               size_t num_items, uint32_t weight,
                               bishfpm_trigger_cb cb, void *udata);

/* Query decayed group count at now_ms, clamped to the group watermark. */
double bishfpm_group_rate(bishfpm_t *engine, const char *group_key,
                          uint64_t now_ms);

/* Query decayed item count at now_ms, clamped to the group watermark. */
double bishfpm_item_rate(bishfpm_t *engine, const char *group_key,
                         const char *item, uint64_t now_ms);

/* Query the pattern upper estimate at now_ms, clamped to the group watermark.
 * Explicit heuristic plugins return an uncertified estimate instead.
 * Use bishfpm_pattern_bounds to distinguish unknown absence from zero support.
 */
double bishfpm_pattern_rate(bishfpm_t *engine, const char *group_key,
                            const char *pattern, uint64_t now_ms);

/* full maintenance: remove groups, facet items, and SS/FSS patterns strictly
 * below min_rate; idle prefixed facets and expired cooldowns are reclaimed;
 * returns groups removed, not items or patterns */
size_t bishfpm_prune(bishfpm_t *engine, uint64_t now_ms, double min_rate);

typedef struct {
  size_t retained_items, item_limit, remaining_items;
} bishfpm_vocabulary_stats_t;
/* read-only; returns 1 for an existing group; missing/invalid returns 0 */
int bishfpm_get_vocabulary_stats(const bishfpm_t *, const char *group,
                                 bishfpm_vocabulary_stats_t *);

typedef struct {
  uint64_t candidates_evaluated, resident_updates, admissions;
  uint64_t replacements, filtered_updates, rejected_updates,
      zero_weight_queries;
  size_t resident_patterns, resident_capacity;
} bishfpm_pattern_pressure_t;
/* General SS/FSS only. NULL group selects engine totals, including counters
 * from removed groups; a named group selects its current lifetime. Gauges
 * describe currently retained groups. Admissions include replacements.
 * evaluated = resident_updates + admissions + filtered_updates +
 * rejected_updates
 *             + zero_weight_queries.
 * Filtered updates leave a nonresident candidate in the FSS sketch; rejected
 * updates overflow a store count. Zero effective weights count separately as
 * queries without changing store state. No time is advanced by this snapshot.
 * Missing groups, numeric engines, or invalid arguments return 0 and leave out
 * unchanged. Read-only snapshots do not reset counters. Differences between
 * snapshots give interval replacement/filter rates, not measured recall. */
int bishfpm_get_pattern_pressure(const bishfpm_t *, const char *group,
                                 bishfpm_pattern_pressure_t *out);

typedef struct {
  bishfpm_memory_mode_t mode;
  size_t current_bytes, peak_bytes, limit_bytes;
  uint64_t allocation_denials, event_rejections;
} bishfpm_memory_stats_t;
/* Dynamic mode reports exact current and peak requested payload. Denials
 * include optional maintenance; event_rejections counts required reservations
 * denied by the memory cap. Such event failures also count in the existing
 * allocation_failure reason and budget_rejections statistic. Conservative mode
 * reports current payload and configured limit; peak/denial fields are zero
 * because it uses a static bound rather than an allocation ledger. */
void bishfpm_get_memory_stats(const bishfpm_t *, bishfpm_memory_stats_t *);

/* query engine statistics */
void bishfpm_get_stats(const bishfpm_t *engine, bishfpm_stats_t *out);

/* Snapshot cumulative rejection reasons; NULL arguments leave output unchanged.
 * The sum equals events_rejected. Reading does not reset counters. */
void bishfpm_get_rejection_stats(const bishfpm_t *engine,
                                 bishfpm_rejection_stats_t *out);

/* query library version */
const char *bishfpm_version(void);

#ifdef __cplusplus
}
#endif

#endif /* BISHFPM_H */
