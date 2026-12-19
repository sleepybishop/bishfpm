#ifndef BISHFPM_FACET_H
#define BISHFPM_FACET_H

#include "bishfpm.h"
#include "internal.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct facet_table facet_table_t;

typedef struct {
  double fast_lower;
  double fast_upper;
  double slow_rate;
  bool present;
  bool dropped; /* true when prefix exceeded max_facets_per_group */
} facet_update_t;

typedef struct {
  uint32_t created[256];
  size_t count;
  bool created_default;
} facet_reservation_t;

#define FACET_UNDO_MAX_SWAPS 16U

typedef struct {
  uint32_t facet_idx;
  uint32_t sketch_idx;
  uint64_t old_max_time_ms;
  double old_sketch_fast;
  double old_sketch_slow;
  uint64_t old_sketch_time;
  uint64_t old_entry_hash;
  double old_entry_fast;
  double old_entry_error;
  double old_entry_slow;
  uint64_t old_entry_time;
  uint16_t heap_idx;
  uint16_t old_entry_len;
  uint16_t swaps[FACET_UNDO_MAX_SWAPS][2];
  uint8_t n_swaps;
  uint8_t op;
  char old_entry_key[BISHFPM_MAX_ITEM_LEN];
} facet_undo_t;

BISHFPM_PRIVATE size_t facet_table_max_bytes(uint32_t max_facets,
                                             uint32_t facet_capacity);
BISHFPM_PRIVATE facet_table_t *
facet_table_new(uint32_t max_facets, uint32_t facet_capacity, char delimiter,
                uint64_t hash_seed, bishfpm_memory_budget_t *budget);
BISHFPM_PRIVATE void facet_table_free(facet_table_t *tbl);
BISHFPM_PRIVATE size_t facet_table_current_bytes(const facet_table_t *tbl);
BISHFPM_PRIVATE size_t facet_table_item_count(const facet_table_t *tbl);

/* reserve any facets needed for keys[0..count-1] before mutating counts */
BISHFPM_PRIVATE bool facet_table_prepare(facet_table_t *tbl,
                                         const char *const *keys,
                                         const size_t *lengths, size_t count,
                                         uint64_t now, double slow_half,
                                         facet_reservation_t *out);

/* release facets newly allocated by facet_table_prepare on event rejection */
BISHFPM_PRIVATE void facet_table_rollback(facet_table_t *tbl,
                                          const facet_reservation_t *res);

/* update item in its prefix facet with already-discounted weights; optionally
 * populates undo so rejected preflight events can restore exact facet state */
BISHFPM_PRIVATE facet_update_t facet_table_update(
    facet_table_t *tbl, const char *key, size_t length, uint64_t hash,
    double fast_weight, double slow_weight, uint64_t now, double fast_half,
    double slow_half, facet_undo_t *undo);

/* roll back a batch of facet_table_update calls in exact reverse order */
BISHFPM_PRIVATE void facet_table_undo(facet_table_t *tbl,
                                      const facet_undo_t *undos, size_t count);

/* query decayed fast count for an item */
BISHFPM_PRIVATE double facet_table_query(const facet_table_t *tbl,
                                         const char *key, uint64_t now,
                                         double fast_half);

/* prune weak entries across all allocated facets */
BISHFPM_PRIVATE size_t facet_table_prune(facet_table_t *tbl, uint64_t now,
                                         double fast_half, double slow_half,
                                         double min_rate);

/* compute fast/slow surge ratio according to configured mode */
BISHFPM_PRIVATE double facet_surge_score(bishfpm_surge_mode_t mode,
                                         double fast_lower, double slow_rate,
                                         double group_fast, double group_slow,
                                         uint64_t elapsed_ms, double fast_half,
                                         double slow_half);

/* test explicit burst mixture model: s_f >= b + min_burst_fraction * (1 - b) */
BISHFPM_PRIVATE bool facet_burst_passes(double fast_lower, double slow_rate,
                                        double group_fast, double group_slow,
                                        double min_burst_fraction);

#endif
