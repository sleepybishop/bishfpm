#ifndef BISHFPM_INTERSECT_H
#define BISHFPM_INTERSECT_H

#include "bishfpm.h"
#include "internal.h"
#include "store.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct intersect_index intersect_index_t;

typedef struct {
  double inherited_lower;
  double store_lower;
  bool genitor_covered;
  bool found;
} intersect_genitor_state_t;

typedef struct {
  uint64_t hash;
  uint16_t item_count;
  uint16_t pattern_len;
  uint16_t item_indices[BISHFPM_MAX_ITEMSET_ORDER];
  char pattern[BISHFPM_MAX_PATTERN_LEN];
  double genitor_lower; /* max live support of a strict resident superset */
  double
      inherited_lower; /* separate decayed inherited support (not in store) */
  double live_genitor; /* resolved live parent support after pass 1 */
  uint64_t genitor_hash;
  uint32_t genitor_slot;
  bool genitor_covered;
  topk_result_t update;
} wide_candidate_t;

BISHFPM_PRIVATE size_t intersect_max_bytes(uint32_t capacity,
                                           uint32_t max_order);
BISHFPM_PRIVATE intersect_index_t *
intersect_new(uint32_t capacity, uint32_t max_order, uint64_t hash_seed,
              bishfpm_memory_budget_t *budget);
BISHFPM_PRIVATE void intersect_free(intersect_index_t *idx);
BISHFPM_PRIVATE size_t intersect_current_bytes(const intersect_index_t *idx);
BISHFPM_PRIVATE uint16_t intersect_max_item_count(const intersect_index_t *idx);

/* insert or refresh a resident pattern in the shadow intersection index */
BISHFPM_PRIVATE void
intersect_upsert(intersect_index_t *idx, const store_t *store,
                 const char *pattern, size_t pattern_len, uint64_t pattern_hash,
                 const uint64_t *item_hashes, const uint16_t *item_offsets,
                 const uint16_t *item_lengths, uint16_t item_count, double rate,
                 double store_lower, double inherited_lower,
                 bool genitor_covered, uint64_t now, double half_life);

/* look up decayed genitor state for an already-indexed pattern */
BISHFPM_PRIVATE void intersect_lookup_genitor(const intersect_index_t *idx,
                                              const char *pattern,
                                              size_t pattern_len,
                                              uint64_t pattern_hash,
                                              uint64_t now, double half_life,
                                              intersect_genitor_state_t *out);

/* look up reconciled effective lower support for an already-indexed pattern */
BISHFPM_PRIVATE double
intersect_lookup_effective(const intersect_index_t *idx, const char *pattern,
                           size_t pattern_len, uint64_t pattern_hash,
                           double live_store_lower, uint64_t now,
                           double half_life);

/* collect up to max_out unique proper intersections E ∩ R into out[1..]
 * without mutating idx; stale non-resident slots are reported in stale_out */
BISHFPM_PRIVATE size_t intersect_collect(
    const intersect_index_t *idx, const store_t *store,
    const char *const *e_items, const size_t *e_lengths,
    const uint64_t *e_hashes, uint16_t e_count, uint32_t min_order,
    uint32_t max_out, bool collect_genitor, bool collect_root_genitor,
    uint64_t now, double half_life, wide_candidate_t *candidates,
    uint32_t *stale_out, size_t *stale_count);

/* evict previously collected stale slots after an event commits */
BISHFPM_PRIVATE void intersect_evict_slots(intersect_index_t *idx,
                                           const uint32_t *slots, size_t count);

/* query live effective support of an indexed slot if still resident in store */
BISHFPM_PRIVATE double
intersect_slot_live_effective(const intersect_index_t *idx,
                              const store_t *store, uint32_t slot,
                              uint64_t hash, uint64_t now, double half_life);

/* drop any indexed resident pattern no longer present in store */
BISHFPM_PRIVATE void intersect_prune(intersect_index_t *idx,
                                     const store_t *store, uint64_t now);

#endif
