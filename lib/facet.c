#include "facet.h"
#include <float.h>
#include <math.h>
#include <string.h>

typedef struct {
  uint64_t hash;
  double fast_rate;
  double fast_error;
  double slow_rate;
  uint64_t last_time_ms;
  uint16_t length;
  char key[BISHFPM_MAX_ITEM_LEN];
} facet_entry_t;

typedef struct {
  uint64_t hash;
  uint32_t idx;
  bool occupied;
} facet_slot_t;

typedef struct {
  double fast_count;
  double slow_count;
  uint64_t time_ms;
} facet_sketch_cell_t;

typedef struct {
  uint64_t prefix_hash;
  uint16_t prefix_len;
  bool active;
  char prefix[BISHFPM_MAX_ITEM_LEN];
  uint32_t heap_size;
  uint64_t max_time_ms;
  double pruned_slow_bound;
  uint64_t pruned_slow_time_ms;
  facet_entry_t *heap;
  facet_slot_t *slot_map;
  facet_sketch_cell_t *sketch;
} facet_t;

#define FACET_RECLAIMED_CAP 32U
#define FACET_SPILL_ROWS 3U
#define FACET_SPILL_WIDTH 64U

typedef struct {
  uint64_t prefix_hash;
  double slow_bound;
  uint64_t time_ms;
} reclaimed_facet_t;

typedef struct {
  double slow_bound;
  uint64_t time_ms;
} reclaimed_spill_cell_t;

struct facet_table {
  bishfpm_memory_budget_t *budget;
  uint32_t max_facets;
  uint32_t facet_count;
  uint32_t capacity;
  uint32_t slot_cap;
  uint32_t sketch_width;
  uint32_t prefix_cap;
  uint64_t hash_seed;
  char delimiter;
  bool has_reclaimed_spill;
  uint64_t spill_max_time_ms;
  size_t current_bytes;
  reclaimed_facet_t reclaimed[FACET_RECLAIMED_CAP];
  reclaimed_spill_cell_t reclaimed_spill[FACET_SPILL_ROWS][FACET_SPILL_WIDTH];
  facet_t *facets;
  facet_slot_t *prefix_map;
};

static uint32_t facet_slot_cap(uint32_t capacity) {
  return (uint32_t)next_pow2((size_t)capacity * 2);
}

static uint32_t facet_sketch_width(uint32_t capacity) { return capacity * 4; }

static size_t single_facet_alloc_bytes(uint32_t capacity) {
  size_t slots = facet_slot_cap(capacity);
  size_t width = facet_sketch_width(capacity);
  return (size_t)capacity * sizeof(facet_entry_t) +
         slots * sizeof(facet_slot_t) + width * sizeof(facet_sketch_cell_t);
}

size_t facet_table_max_bytes(uint32_t max_facets, uint32_t facet_capacity) {
  size_t prefix_cap = next_pow2((size_t)max_facets * 2);
  if (!max_facets || !facet_capacity || !prefix_cap)
    return SIZE_MAX;
  size_t facets_arr, prefix_arr, per_facet, all_facets, total;
  if (!size_mul(max_facets, sizeof(facet_t), &facets_arr) ||
      !size_mul(prefix_cap, sizeof(facet_slot_t), &prefix_arr))
    return SIZE_MAX;
  size_t slots = facet_slot_cap(facet_capacity);
  size_t width = facet_sketch_width(facet_capacity);
  size_t h_bytes, m_bytes, s_bytes;
  if (!size_mul(facet_capacity, sizeof(facet_entry_t), &h_bytes) ||
      !size_mul(slots, sizeof(facet_slot_t), &m_bytes) ||
      !size_mul(width, sizeof(facet_sketch_cell_t), &s_bytes) ||
      !size_add(h_bytes, m_bytes, &per_facet) ||
      !size_add(per_facet, s_bytes, &per_facet) ||
      !size_mul(max_facets, per_facet, &all_facets) ||
      !size_add(sizeof(facet_table_t), facets_arr, &total) ||
      !size_add(total, prefix_arr, &total) ||
      !size_add(total, all_facets, &total))
    return SIZE_MAX;
  return total;
}

static bool facet_init_storage(facet_table_t *tbl, facet_t *b) {
  if (b->heap)
    return true;
  b->heap = memory_calloc(tbl->budget, tbl->capacity, sizeof(facet_entry_t));
  if (!b->heap)
    return false;
  b->slot_map = memory_calloc(tbl->budget, tbl->slot_cap, sizeof(facet_slot_t));
  if (!b->slot_map) {
    memory_free(tbl->budget, b->heap, tbl->capacity * sizeof(facet_entry_t));
    b->heap = NULL;
    return false;
  }
  b->sketch = memory_calloc(tbl->budget, tbl->sketch_width,
                            sizeof(facet_sketch_cell_t));
  if (!b->sketch) {
    memory_free(tbl->budget, b->slot_map, tbl->slot_cap * sizeof(facet_slot_t));
    memory_free(tbl->budget, b->heap, tbl->capacity * sizeof(facet_entry_t));
    b->heap = NULL;
    b->slot_map = NULL;
    return false;
  }
  tbl->current_bytes += single_facet_alloc_bytes(tbl->capacity);
  return true;
}

static void facet_free_storage(facet_table_t *tbl, facet_t *b) {
  if (!b->heap)
    return;
  memory_free(tbl->budget, b->heap, tbl->capacity * sizeof(facet_entry_t));
  memory_free(tbl->budget, b->slot_map, tbl->slot_cap * sizeof(facet_slot_t));
  memory_free(tbl->budget, b->sketch,
              tbl->sketch_width * sizeof(facet_sketch_cell_t));
  tbl->current_bytes -= single_facet_alloc_bytes(tbl->capacity);
  b->heap = NULL;
  b->slot_map = NULL;
  b->sketch = NULL;
  b->heap_size = 0;
}

facet_table_t *facet_table_new(uint32_t max_facets, uint32_t facet_capacity,
                               char delimiter, uint64_t hash_seed,
                               bishfpm_memory_budget_t *budget) {
  if (!max_facets || !facet_capacity)
    return NULL;
  size_t prefix_cap = next_pow2((size_t)max_facets * 2);
  if (!prefix_cap)
    return NULL;
  facet_table_t *tbl = memory_calloc(budget, 1, sizeof(*tbl));
  if (!tbl)
    return NULL;
  tbl->budget = budget;
  tbl->max_facets = max_facets;
  tbl->facet_count = 1; /* facet 0 is reserved for unprefixed items */
  tbl->capacity = facet_capacity;
  tbl->slot_cap = facet_slot_cap(facet_capacity);
  tbl->sketch_width = facet_sketch_width(facet_capacity);
  tbl->prefix_cap = (uint32_t)prefix_cap;
  tbl->hash_seed = hash_seed;
  tbl->delimiter = delimiter;
  tbl->current_bytes = sizeof(*tbl);
  tbl->facets = memory_calloc(budget, max_facets, sizeof(facet_t));
  if (!tbl->facets) {
    memory_free(budget, tbl, sizeof(*tbl));
    return NULL;
  }
  tbl->current_bytes += (size_t)max_facets * sizeof(facet_t);
  tbl->prefix_map = memory_calloc(budget, prefix_cap, sizeof(facet_slot_t));
  if (!tbl->prefix_map) {
    memory_free(budget, tbl->facets, (size_t)max_facets * sizeof(facet_t));
    memory_free(budget, tbl, sizeof(*tbl));
    return NULL;
  }
  tbl->current_bytes += prefix_cap * sizeof(facet_slot_t);
  tbl->facets[0].active = true;
  return tbl;
}

void facet_table_free(facet_table_t *tbl) {
  if (!tbl)
    return;
  for (uint32_t i = 0; i < tbl->max_facets; i++)
    facet_free_storage(tbl, &tbl->facets[i]);
  memory_free(tbl->budget, tbl->prefix_map,
              (size_t)tbl->prefix_cap * sizeof(facet_slot_t));
  memory_free(tbl->budget, tbl->facets,
              (size_t)tbl->max_facets * sizeof(facet_t));
  memory_free(tbl->budget, tbl, sizeof(*tbl));
}

size_t facet_table_current_bytes(const facet_table_t *tbl) {
  return tbl ? tbl->current_bytes : 0;
}

size_t facet_table_item_count(const facet_table_t *tbl) {
  if (!tbl)
    return 0;
  size_t count = 0;
  for (uint32_t i = 0; i < tbl->max_facets; i++) {
    if (tbl->facets[i].active)
      count += tbl->facets[i].heap_size;
  }
  return count;
}

/* extract field prefix length before delimiter; 0 routes to facet 0 */
static size_t extract_prefix(const facet_table_t *tbl, const char *key,
                             size_t length) {
  if (!tbl->delimiter)
    return 0;
  const char *sep = memchr(key, (unsigned char)tbl->delimiter, length);
  if (!sep || sep == key)
    return 0;
  return (size_t)(sep - key);
}

static void map_set(facet_slot_t *map, uint32_t cap, uint64_t hash,
                    uint32_t idx) {
  size_t mask = (size_t)cap - 1;
  size_t s = (size_t)(hash & mask);
  while (map[s].occupied) {
    if (map[s].hash == hash && map[s].idx == idx)
      return;
    s = (s + 1) & mask;
  }
  map[s].hash = hash;
  map[s].idx = idx;
  map[s].occupied = true;
}

/* backward-shift delete to preserve open-addressing probe chains */
static void map_remove(facet_slot_t *map, uint32_t cap, uint64_t hash,
                       uint32_t idx) {
  size_t mask = (size_t)cap - 1;
  size_t s = (size_t)(hash & mask);
  while (map[s].occupied) {
    if (map[s].hash == hash && map[s].idx == idx)
      break;
    s = (s + 1) & mask;
  }
  if (!map[s].occupied)
    return;
  size_t hole = s;
  for (size_t p = (s + 1) & mask; map[p].occupied; p = (p + 1) & mask) {
    size_t home = (size_t)(map[p].hash & mask);
    if (((p - home) & mask) >= ((p - hole) & mask)) {
      map[hole] = map[p];
      hole = p;
    }
  }
  map[hole].occupied = false;
}

static facet_t *find_prefix_facet(const facet_table_t *tbl, const char *prefix,
                                  size_t prefix_len, uint64_t *out_hash) {
  if (!prefix_len)
    return &tbl->facets[0];
  uint64_t h = bishfpm_murmur3_64(prefix, prefix_len, tbl->hash_seed);
  if (out_hash)
    *out_hash = h;
  size_t mask = (size_t)tbl->prefix_cap - 1;
  size_t idx = (size_t)(h & mask);
  while (tbl->prefix_map[idx].occupied) {
    if (tbl->prefix_map[idx].hash == h) {
      facet_t *b = &tbl->facets[tbl->prefix_map[idx].idx];
      if (b->prefix_len == prefix_len &&
          memcmp(b->prefix, prefix, prefix_len) == 0)
        return b;
    }
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static void reclaimed_spill_record(facet_table_t *tbl, uint64_t prefix_hash,
                                   double bound, uint64_t rec_time,
                                   uint64_t now, double slow_half) {
  if (bound <= 0.0 || slow_half <= 0.0)
    return;
  uint64_t base_now = effective_time(now, rec_time);
  for (size_t r = 0; r < FACET_SPILL_ROWS; r++) {
    size_t idx =
        (size_t)((prefix_hash >> (r * 21U)) & (FACET_SPILL_WIDTH - 1U));
    reclaimed_spill_cell_t *c = &tbl->reclaimed_spill[r][idx];
    uint64_t eff = effective_time(base_now, c->time_ms);
    double cur = decay_since(c->slow_bound, c->time_ms, eff, slow_half);
    double inc = decay_since(bound, rec_time, eff, slow_half);
    c->slow_bound = fmax(cur, inc);
    c->time_ms = eff;
    if (eff > tbl->spill_max_time_ms)
      tbl->spill_max_time_ms = eff;
  }
  tbl->has_reclaimed_spill = true;
}

static double reclaimed_spill_query(const facet_table_t *tbl,
                                    uint64_t prefix_hash, uint64_t now,
                                    double slow_half, uint64_t *out_time) {
  if (!tbl->has_reclaimed_spill || slow_half <= 0.0)
    return 0.0;
  uint64_t ref = effective_time(now, tbl->spill_max_time_ms);
  double best = DBL_MAX;
  for (size_t r = 0; r < FACET_SPILL_ROWS; r++) {
    size_t idx =
        (size_t)((prefix_hash >> (r * 21U)) & (FACET_SPILL_WIDTH - 1U));
    const reclaimed_spill_cell_t *c = &tbl->reclaimed_spill[r][idx];
    if (c->slow_bound <= 0.0)
      return 0.0;
    double val = decay_since(c->slow_bound, c->time_ms, ref, slow_half);
    if (val < best)
      best = val;
  }
  if (best == DBL_MAX)
    return 0.0;
  if (out_time)
    *out_time = ref;
  return best;
}

static void reclaimed_record(facet_table_t *tbl, uint64_t prefix_hash,
                             double bound, uint64_t now, double slow_half) {
  if (bound <= 0.0 || slow_half <= 0.0)
    return;
  size_t empty = FACET_RECLAIMED_CAP;
  size_t weakest = 0;
  double weakest_val = DBL_MAX;
  for (size_t i = 0; i < FACET_RECLAIMED_CAP; i++) {
    reclaimed_facet_t *r = &tbl->reclaimed[i];
    if (r->slow_bound > 0.0 && r->prefix_hash == prefix_hash) {
      uint64_t eff = effective_time(now, r->time_ms);
      double cur = decay_since(r->slow_bound, r->time_ms, eff, slow_half);
      double inc = decay_since(bound, now, eff, slow_half);
      r->slow_bound = fmax(cur, inc);
      r->time_ms = eff;
      return;
    }
    if (r->slow_bound <= 0.0) {
      if (empty == FACET_RECLAIMED_CAP)
        empty = i;
    } else {
      double cur = decay_since(r->slow_bound, r->time_ms, now, slow_half);
      if (cur < weakest_val) {
        weakest_val = cur;
        weakest = i;
      }
    }
  }
  if (empty < FACET_RECLAIMED_CAP) {
    tbl->reclaimed[empty].prefix_hash = prefix_hash;
    tbl->reclaimed[empty].slow_bound = bound;
    tbl->reclaimed[empty].time_ms = now;
  } else if (bound > weakest_val) {
    reclaimed_facet_t *w = &tbl->reclaimed[weakest];
    reclaimed_spill_record(tbl, w->prefix_hash, w->slow_bound, w->time_ms, now,
                           slow_half);
    w->prefix_hash = prefix_hash;
    w->slow_bound = bound;
    w->time_ms = now;
  } else {
    reclaimed_spill_record(tbl, prefix_hash, bound, now, now, slow_half);
  }
}

static void reclaimed_lookup(const facet_table_t *tbl, uint64_t prefix_hash,
                             double *bound, uint64_t *time_ms) {
  *bound = 0.0;
  *time_ms = 0;
  for (size_t i = 0; i < FACET_RECLAIMED_CAP; i++) {
    const reclaimed_facet_t *r = &tbl->reclaimed[i];
    if (r->slow_bound > 0.0 && r->prefix_hash == prefix_hash) {
      *bound = r->slow_bound;
      *time_ms = r->time_ms;
      return;
    }
  }
}

/* reclaim a prefixed facet slot and release its backing arrays */
static void facet_reclaim(facet_table_t *tbl, uint32_t bidx) {
  facet_t *b = &tbl->facets[bidx];
  if (!bidx || !b->active)
    return;
  map_remove(tbl->prefix_map, tbl->prefix_cap, b->prefix_hash, bidx);
  facet_free_storage(tbl, b);
  b->active = false;
  b->prefix_hash = 0;
  b->prefix_len = 0;
  b->prefix[0] = '\0';
  b->max_time_ms = 0;
  b->pruned_slow_bound = 0.0;
  b->pruned_slow_time_ms = 0;
  tbl->facet_count--;
}

/* returns facet pointer, NULL if dropped (overflow) or alloc failure */
static facet_t *resolve_facet(facet_table_t *tbl, const char *key,
                              size_t length, uint64_t now, double slow_half,
                              bool *alloc_failed, uint32_t *created_idx,
                              bool *created_default) {
  size_t plen = extract_prefix(tbl, key, length);
  if (!plen) {
    facet_t *b0 = &tbl->facets[0];
    bool was_empty = b0->heap == NULL;
    if (!facet_init_storage(tbl, b0)) {
      *alloc_failed = true;
      return NULL;
    }
    if (was_empty && created_default)
      *created_default = true;
    return b0;
  }
  uint64_t phash = 0;
  facet_t *existing = find_prefix_facet(tbl, key, plen, &phash);
  if (existing) {
    if (!facet_init_storage(tbl, existing)) {
      *alloc_failed = true;
      return NULL;
    }
    return existing;
  }
  if (tbl->facet_count >= tbl->max_facets)
    return NULL; /* drop overflow prefix cleanly */
  uint32_t bidx = 0;
  for (uint32_t i = 1; i < tbl->max_facets; i++) {
    if (!tbl->facets[i].active) {
      bidx = i;
      break;
    }
  }
  if (!bidx)
    return NULL;
  facet_t *b = &tbl->facets[bidx];
  if (!facet_init_storage(tbl, b)) {
    *alloc_failed = true;
    return NULL;
  }
  b->active = true;
  b->prefix_hash = phash;
  b->prefix_len = (uint16_t)plen;
  memcpy(b->prefix, key, plen);
  b->prefix[plen] = '\0';
  /* restore any reclaimed slow baseline scoped to this exact prefix hash */
  reclaimed_lookup(tbl, phash, &b->pruned_slow_bound, &b->pruned_slow_time_ms);
  if (slow_half > 0.0 && tbl->has_reclaimed_spill) {
    uint64_t st = 0;
    double sp = reclaimed_spill_query(tbl, phash, now, slow_half, &st);
    if (sp > 0.0) {
      uint64_t ref = effective_time(st, b->pruned_slow_time_ms);
      double ex = b->pruned_slow_bound > 0.0
                      ? decay_since(b->pruned_slow_bound,
                                    b->pruned_slow_time_ms, ref, slow_half)
                      : 0.0;
      double sp_ref = decay_since(sp, st, ref, slow_half);
      if (sp_ref > ex) {
        b->pruned_slow_bound = sp_ref;
        b->pruned_slow_time_ms = ref;
      }
    }
  }
  map_set(tbl->prefix_map, tbl->prefix_cap, phash, bidx);
  tbl->facet_count++;
  if (created_idx)
    *created_idx = bidx;
  return b;
}

void facet_table_rollback(facet_table_t *tbl, const facet_reservation_t *res) {
  if (!tbl || !res)
    return;
  for (size_t i = res->count; i-- > 0;)
    facet_reclaim(tbl, res->created[i]);
  if (res->created_default) {
    facet_free_storage(tbl, &tbl->facets[0]);
    tbl->facets[0].max_time_ms = 0;
  }
}

bool facet_table_prepare(facet_table_t *tbl, const char *const *keys,
                         const size_t *lengths, size_t count, uint64_t now,
                         double slow_half, facet_reservation_t *out) {
  facet_reservation_t local = {0};
  facet_reservation_t *res = out ? out : &local;
  res->count = 0;
  res->created_default = false;
  for (size_t i = 0; i < count; i++) {
    bool alloc_failed = false;
    uint32_t bidx = 0;
    bool def_created = false;
    resolve_facet(tbl, keys[i], lengths[i], now, slow_half, &alloc_failed,
                  &bidx, &def_created);
    if (bidx && res->count < 256)
      res->created[res->count++] = bidx;
    if (def_created)
      res->created_default = true;
    if (alloc_failed) {
      facet_table_rollback(tbl, res);
      res->count = 0;
      res->created_default = false;
      return false;
    }
  }
  return true;
}

static inline uint32_t sketch_bucket(const facet_table_t *tbl, uint64_t hash) {
  return (uint32_t)(hash % tbl->sketch_width);
}

static inline double entry_fast(const facet_entry_t *e, uint64_t now,
                                double fast_half) {
  return decay_since(e->fast_rate, e->last_time_ms, now, fast_half);
}

static inline double entry_error(const facet_entry_t *e, uint64_t now,
                                 double fast_half) {
  return decay_since(e->fast_error, e->last_time_ms, now, fast_half);
}

static inline double entry_slow(const facet_entry_t *e, uint64_t now,
                                double slow_half) {
  return slow_half > 0
             ? decay_since(e->slow_rate, e->last_time_ms, now, slow_half)
             : 0.0;
}

static bool slot_find(const facet_table_t *tbl, const facet_t *b,
                      const char *key, size_t length, uint64_t hash,
                      uint32_t *out_idx) {
  if (!b->slot_map)
    return false;
  size_t mask = (size_t)tbl->slot_cap - 1;
  size_t s = (size_t)(hash & mask);
  while (b->slot_map[s].occupied) {
    if (b->slot_map[s].hash == hash) {
      uint32_t hi = b->slot_map[s].idx;
      if (b->heap[hi].length == length &&
          memcmp(b->heap[hi].key, key, length) == 0) {
        *out_idx = hi;
        return true;
      }
    }
    s = (s + 1) & mask;
  }
  return false;
}

static void slot_set(const facet_table_t *tbl, facet_t *b, uint64_t hash,
                     uint32_t heap_idx) {
  map_set(b->slot_map, tbl->slot_cap, hash, heap_idx);
}

static void slot_update_idx(const facet_table_t *tbl, facet_t *b, uint64_t hash,
                            uint32_t old_idx, uint32_t new_idx) {
  size_t mask = (size_t)tbl->slot_cap - 1;
  size_t s = (size_t)(hash & mask);
  while (b->slot_map[s].occupied) {
    if (b->slot_map[s].hash == hash && b->slot_map[s].idx == old_idx) {
      b->slot_map[s].idx = new_idx;
      return;
    }
    s = (s + 1) & mask;
  }
}

static void slot_remove(const facet_table_t *tbl, facet_t *b,
                        uint32_t heap_idx) {
  map_remove(b->slot_map, tbl->slot_cap, b->heap[heap_idx].hash, heap_idx);
}

static void heap_swap(const facet_table_t *tbl, facet_t *b, uint32_t i,
                      uint32_t j) {
  uint64_t hi = b->heap[i].hash;
  uint64_t hj = b->heap[j].hash;
  facet_entry_t tmp = b->heap[i];
  b->heap[i] = b->heap[j];
  b->heap[j] = tmp;
  size_t mask = (size_t)tbl->slot_cap - 1;
  size_t si = (size_t)(hi & mask);
  while (b->slot_map[si].occupied &&
         !(b->slot_map[si].hash == hi && b->slot_map[si].idx == i))
    si = (si + 1) & mask;
  size_t sj = (size_t)(hj & mask);
  while (b->slot_map[sj].occupied &&
         !(b->slot_map[sj].hash == hj && b->slot_map[sj].idx == j))
    sj = (sj + 1) & mask;
  b->slot_map[si].idx = j;
  b->slot_map[sj].idx = i;
}

static void heapify_up(const facet_table_t *tbl, facet_t *b, uint32_t idx,
                       uint64_t now, double fast_half, facet_undo_t *undo) {
  while (idx > 0) {
    uint32_t parent = (idx - 1) / 2;
    if (entry_fast(&b->heap[idx], now, fast_half) <
        entry_fast(&b->heap[parent], now, fast_half)) {
      if (undo && undo->n_swaps < FACET_UNDO_MAX_SWAPS) {
        undo->swaps[undo->n_swaps][0] = (uint16_t)idx;
        undo->swaps[undo->n_swaps][1] = (uint16_t)parent;
        undo->n_swaps++;
      }
      heap_swap(tbl, b, idx, parent);
      idx = parent;
    } else {
      break;
    }
  }
}

static void heapify_down(const facet_table_t *tbl, facet_t *b, uint32_t idx,
                         uint64_t now, double fast_half, facet_undo_t *undo) {
  for (;;) {
    uint32_t smallest = idx;
    uint32_t left = 2 * idx + 1;
    uint32_t right = 2 * idx + 2;
    double best = entry_fast(&b->heap[smallest], now, fast_half);
    if (left < b->heap_size) {
      double lv = entry_fast(&b->heap[left], now, fast_half);
      if (lv < best) {
        smallest = left;
        best = lv;
      }
    }
    if (right < b->heap_size) {
      double rv = entry_fast(&b->heap[right], now, fast_half);
      if (rv < best) {
        smallest = right;
      }
    }
    if (smallest == idx)
      break;
    if (undo && undo->n_swaps < FACET_UNDO_MAX_SWAPS) {
      undo->swaps[undo->n_swaps][0] = (uint16_t)idx;
      undo->swaps[undo->n_swaps][1] = (uint16_t)smallest;
      undo->n_swaps++;
    }
    heap_swap(tbl, b, idx, smallest);
    idx = smallest;
  }
}

static void sketch_record(const facet_table_t *tbl, facet_t *b, uint64_t hash,
                          double fast_val, double slow_val, uint64_t now,
                          double fast_half, double slow_half) {
  facet_sketch_cell_t *cell = &b->sketch[sketch_bucket(tbl, hash)];
  double cf = decay_since(cell->fast_count, cell->time_ms, now, fast_half);
  double cs = slow_half > 0
                  ? decay_since(cell->slow_count, cell->time_ms, now, slow_half)
                  : 0.0;
  cell->fast_count = fmax(cf, fast_val);
  cell->slow_count = fmax(cs, slow_val);
  cell->time_ms = now;
}

enum {
  FACET_UNDO_NONE = 0,
  FACET_UNDO_SKETCH,
  FACET_UNDO_RESIDENT,
  FACET_UNDO_APPEND,
  FACET_UNDO_REPLACE
};

static void record_undo_entry(facet_undo_t *undo, const facet_entry_t *e) {
  undo->old_entry_hash = e->hash;
  undo->old_entry_fast = e->fast_rate;
  undo->old_entry_error = e->fast_error;
  undo->old_entry_slow = e->slow_rate;
  undo->old_entry_time = e->last_time_ms;
  undo->old_entry_len = e->length;
  memcpy(undo->old_entry_key, e->key, (size_t)e->length + 1);
}

static void record_undo_sketch(facet_undo_t *undo, uint32_t sidx,
                               const facet_sketch_cell_t *cell) {
  undo->sketch_idx = sidx;
  undo->old_sketch_fast = cell->fast_count;
  undo->old_sketch_slow = cell->slow_count;
  undo->old_sketch_time = cell->time_ms;
}

static facet_update_t
facet_update_resident(const facet_table_t *tbl, facet_t *b, uint32_t bidx,
                      uint32_t idx, uint64_t orig_max_time, double fast_weight,
                      double slow_weight, uint64_t now, double fast_half,
                      double slow_half, facet_undo_t *undo) {
  facet_update_t r = {0};
  facet_entry_t *e = &b->heap[idx];
  double fr = entry_fast(e, now, fast_half);
  double fe = entry_error(e, now, fast_half);
  double sr = entry_slow(e, now, slow_half);
  bool add_fast = fast_weight > 0.0;
  bool add_slow = slow_half > 0.0 && slow_weight > 0.0;
  if (add_fast && (fast_weight > DBL_MAX - fr ||
                   (slow_half > 0.0 && slow_weight > DBL_MAX - sr)))
    return r;
  if (add_fast || (add_slow && slow_weight <= DBL_MAX - sr)) {
    if (undo) {
      undo->op = FACET_UNDO_RESIDENT;
      undo->facet_idx = bidx;
      undo->heap_idx = (uint16_t)idx;
      undo->old_max_time_ms = orig_max_time;
      record_undo_entry(undo, e);
    }
    b->max_time_ms = now;
    e->fast_rate = fr + fast_weight;
    e->fast_error = fe;
    e->slow_rate = slow_half > 0.0 ? sr + slow_weight : 0.0;
    e->last_time_ms = now;
    fr = e->fast_rate;
    sr = e->slow_rate;
    if (add_fast)
      heapify_down(tbl, b, idx, now, fast_half, undo);
  }
  r.present = true;
  r.fast_upper = fr;
  r.fast_lower = fmax(0.0, fr - fe);
  r.slow_rate = sr;
  return r;
}

static facet_update_t facet_update_sketch(
    facet_t *b, uint32_t bidx, uint32_t sidx, facet_sketch_cell_t *cell,
    uint64_t orig_max_time, double cf, double cs, double fast_weight,
    double slow_weight, uint64_t now, double slow_half, facet_undo_t *undo) {
  facet_update_t r = {0};
  if (fast_weight > 0.0 ||
      (slow_half > 0.0 && slow_weight > 0.0 && slow_weight <= DBL_MAX - cs)) {
    if (undo) {
      undo->op = FACET_UNDO_SKETCH;
      undo->facet_idx = bidx;
      undo->old_max_time_ms = orig_max_time;
      record_undo_sketch(undo, sidx, cell);
    }
    b->max_time_ms = now;
    cell->fast_count = cf + fast_weight;
    cell->slow_count = slow_half > 0.0 ? cs + slow_weight : 0.0;
    cell->time_ms = now;
    cf = cell->fast_count;
    cs = cell->slow_count;
  }
  r.fast_upper = cf;
  r.slow_rate = cs;
  return r;
}

facet_update_t facet_table_update(facet_table_t *tbl, const char *key,
                                  size_t length, uint64_t hash,
                                  double fast_weight, double slow_weight,
                                  uint64_t now, double fast_half,
                                  double slow_half, facet_undo_t *undo) {
  facet_update_t r = {0};
  if (undo) {
    undo->op = FACET_UNDO_NONE;
    undo->n_swaps = 0;
  }
  bool alloc_failed = false;
  facet_t *b = resolve_facet(tbl, key, length, now, slow_half, &alloc_failed,
                             NULL, NULL);
  if (!b) {
    r.dropped = !alloc_failed;
    return r;
  }
  uint32_t bidx = (uint32_t)(b - tbl->facets);
  uint64_t orig_max_time = b->max_time_ms;
  now = effective_time(now, orig_max_time);
  uint32_t idx;
  if (slot_find(tbl, b, key, length, hash, &idx))
    return facet_update_resident(tbl, b, bidx, idx, orig_max_time, fast_weight,
                                 slow_weight, now, fast_half, slow_half, undo);
  uint32_t sidx = sketch_bucket(tbl, hash);
  facet_sketch_cell_t *cell = &b->sketch[sidx];
  double cf = decay_since(cell->fast_count, cell->time_ms, now, fast_half);
  double cs = slow_half > 0
                  ? decay_since(cell->slow_count, cell->time_ms, now, slow_half)
                  : 0.0;
  if (slow_half > 0.0 && b->pruned_slow_bound > 0.0) {
    double bp = decay_since(b->pruned_slow_bound, b->pruned_slow_time_ms, now,
                            slow_half);
    if (bp > cs)
      cs = bp;
  }
  if (fast_weight == 0.0)
    return facet_update_sketch(b, bidx, sidx, cell, orig_max_time, cf, cs, 0.0,
                               slow_weight, now, slow_half, undo);
  bool full = b->heap_size == tbl->capacity;
  double minimum = full ? entry_fast(&b->heap[0], now, fast_half) : 0.0;
  double min_slow = full ? entry_slow(&b->heap[0], now, slow_half) : 0.0;
  if (fast_weight > DBL_MAX - cf ||
      (slow_half > 0 && slow_weight > DBL_MAX - cs))
    return r;
  if (full && cf + fast_weight < minimum)
    return facet_update_sketch(b, bidx, sidx, cell, orig_max_time, cf, cs,
                               fast_weight, slow_weight, now, slow_half, undo);
  double err = cf;
  double sbase = cs;
  if (full && sidx == sketch_bucket(tbl, b->heap[0].hash)) {
    err = fmax(cf, minimum);
    sbase = fmax(sbase, min_slow);
  }
  if (fast_weight > DBL_MAX - err ||
      (slow_half > 0 && slow_weight > DBL_MAX - sbase))
    return r;
  if (undo) {
    undo->facet_idx = bidx;
    undo->old_max_time_ms = orig_max_time;
    if (full) {
      uint32_t evict_bucket = sketch_bucket(tbl, b->heap[0].hash);
      undo->op = FACET_UNDO_REPLACE;
      undo->heap_idx = 0;
      record_undo_sketch(undo, evict_bucket, &b->sketch[evict_bucket]);
      record_undo_entry(undo, &b->heap[0]);
    } else {
      undo->op = FACET_UNDO_APPEND;
      undo->heap_idx = (uint16_t)b->heap_size;
    }
  }
  b->max_time_ms = now;
  if (full) {
    sketch_record(tbl, b, b->heap[0].hash, minimum, min_slow, now, fast_half,
                  slow_half);
    slot_remove(tbl, b, 0);
    idx = 0;
  } else {
    idx = b->heap_size++;
  }
  facet_entry_t *e = &b->heap[idx];
  e->hash = hash;
  e->length = (uint16_t)length;
  memcpy(e->key, key, length);
  e->key[length] = '\0';
  e->fast_rate = err + fast_weight;
  e->fast_error = err;
  e->slow_rate = slow_half > 0 ? sbase + slow_weight : 0.0;
  e->last_time_ms = now;
  slot_set(tbl, b, hash, idx);
  r.present = true;
  r.fast_upper = e->fast_rate;
  r.fast_lower = fmax(0.0, r.fast_upper - err);
  r.slow_rate = e->slow_rate;
  if (full)
    heapify_down(tbl, b, idx, now, fast_half, undo);
  else
    heapify_up(tbl, b, idx, now, fast_half, undo);
  return r;
}

void facet_table_undo(facet_table_t *tbl, const facet_undo_t *undos,
                      size_t count) {
  if (!tbl || !undos || !count)
    return;
  for (size_t i = count; i-- > 0;) {
    const facet_undo_t *u = &undos[i];
    if (u->op == FACET_UNDO_NONE)
      continue;
    facet_t *b = &tbl->facets[u->facet_idx];
    for (uint8_t s = u->n_swaps; s-- > 0;)
      heap_swap(tbl, b, u->swaps[s][0], u->swaps[s][1]);
    b->max_time_ms = u->old_max_time_ms;
    uint32_t pos = u->heap_idx;
    if (u->op == FACET_UNDO_SKETCH) {
      b->sketch[u->sketch_idx].fast_count = u->old_sketch_fast;
      b->sketch[u->sketch_idx].slow_count = u->old_sketch_slow;
      b->sketch[u->sketch_idx].time_ms = u->old_sketch_time;
    } else if (u->op == FACET_UNDO_RESIDENT) {
      b->heap[pos].fast_rate = u->old_entry_fast;
      b->heap[pos].fast_error = u->old_entry_error;
      b->heap[pos].slow_rate = u->old_entry_slow;
      b->heap[pos].last_time_ms = u->old_entry_time;
    } else if (u->op == FACET_UNDO_APPEND) {
      slot_remove(tbl, b, pos);
      b->heap_size--;
    } else if (u->op == FACET_UNDO_REPLACE) {
      b->sketch[u->sketch_idx].fast_count = u->old_sketch_fast;
      b->sketch[u->sketch_idx].slow_count = u->old_sketch_slow;
      b->sketch[u->sketch_idx].time_ms = u->old_sketch_time;
      slot_remove(tbl, b, 0);
      b->heap[0].hash = u->old_entry_hash;
      b->heap[0].fast_rate = u->old_entry_fast;
      b->heap[0].fast_error = u->old_entry_error;
      b->heap[0].slow_rate = u->old_entry_slow;
      b->heap[0].last_time_ms = u->old_entry_time;
      b->heap[0].length = u->old_entry_len;
      memcpy(b->heap[0].key, u->old_entry_key, (size_t)u->old_entry_len + 1);
      slot_set(tbl, b, u->old_entry_hash, 0);
    }
  }
}

double facet_table_query(const facet_table_t *tbl, const char *key,
                         uint64_t now, double fast_half) {
  if (!tbl || !key || !key[0])
    return 0.0;
  size_t length = strnlen(key, BISHFPM_MAX_ITEM_LEN);
  if (length >= BISHFPM_MAX_ITEM_LEN)
    return 0.0;
  size_t plen = extract_prefix(tbl, key, length);
  const facet_t *b =
      plen ? find_prefix_facet(tbl, key, plen, NULL) : &tbl->facets[0];
  if (!b || !b->heap)
    return 0.0;
  now = effective_time(now, b->max_time_ms);
  uint64_t hash = bishfpm_murmur3_64(key, length, tbl->hash_seed);
  uint32_t idx;
  if (slot_find(tbl, b, key, length, hash, &idx))
    return entry_fast(&b->heap[idx], now, fast_half);
  return 0.0;
}

size_t facet_table_prune(facet_table_t *tbl, uint64_t now, double fast_half,
                         double slow_half, double min_rate) {
  if (!tbl || !tbl->sketch_width)
    return 0;
  size_t removed = 0;
  for (uint32_t bi = 0; bi < tbl->max_facets; bi++) {
    facet_t *b = &tbl->facets[bi];
    if (!b->active || !b->heap)
      continue;
    uint64_t eff = effective_time(now, b->max_time_ms);
    b->max_time_ms = eff;
    if (slow_half > 0.0 && b->pruned_slow_bound > 0.0) {
      b->pruned_slow_bound = decay_since(
          b->pruned_slow_bound, b->pruned_slow_time_ms, eff, slow_half);
      b->pruned_slow_time_ms = eff;
    }
    uint32_t i = 0;
    while (i < b->heap_size) {
      double fr = entry_fast(&b->heap[i], eff, fast_half);
      double sr = entry_slow(&b->heap[i], eff, slow_half);
      if (fr < min_rate) {
        if (slow_half > 0.0 && sr > 0.0) {
          if (sr >= min_rate) {
            sketch_record(tbl, b, b->heap[i].hash, 0.0, sr, eff, fast_half,
                          slow_half);
          } else if (sr > b->pruned_slow_bound) {
            b->pruned_slow_bound = sr;
            b->pruned_slow_time_ms = eff;
          }
        }
        slot_remove(tbl, b, i);
        uint32_t last = --b->heap_size;
        if (i < last) {
          b->heap[i] = b->heap[last];
          slot_update_idx(tbl, b, b->heap[i].hash, last, i);
        }
        removed++;
      } else {
        b->heap[i].fast_error = entry_error(&b->heap[i], eff, fast_half);
        b->heap[i].fast_rate = fr;
        b->heap[i].slow_rate = sr;
        b->heap[i].last_time_ms = eff;
        i++;
      }
    }
    for (uint32_t k = b->heap_size / 2; k > 0; k--)
      heapify_down(tbl, b, k - 1, eff, fast_half, NULL);
    bool sketch_live = false;
    for (uint32_t s = 0; s < tbl->sketch_width; s++) {
      double cf = decay_since(b->sketch[s].fast_count, b->sketch[s].time_ms,
                              eff, fast_half);
      double cs = slow_half > 0
                      ? decay_since(b->sketch[s].slow_count,
                                    b->sketch[s].time_ms, eff, slow_half)
                      : 0.0;
      if (cf < min_rate) {
        b->sketch[s].fast_count = 0.0;
      } else {
        b->sketch[s].fast_count = cf;
        sketch_live = true;
      }
      if (slow_half > 0.0 && cs >= min_rate) {
        b->sketch[s].slow_count = cs;
        sketch_live = true;
      } else {
        if (slow_half > 0.0 && cs > b->pruned_slow_bound) {
          b->pruned_slow_bound = cs;
          b->pruned_slow_time_ms = eff;
        }
        b->sketch[s].slow_count = 0.0;
      }
      b->sketch[s].time_ms = eff;
    }
    /* reclaim idle prefixed facets so ephemeral prefixes never wedge table */
    if (bi > 0 && b->heap_size == 0 && !sketch_live) {
      if (slow_half > 0.0 && b->pruned_slow_bound > 0.0)
        reclaimed_record(tbl, b->prefix_hash, b->pruned_slow_bound, eff,
                         slow_half);
      facet_reclaim(tbl, bi);
    }
  }
  return removed;
}

double facet_surge_score(bishfpm_surge_mode_t mode, double fast_lower,
                         double slow_rate, double group_fast, double group_slow,
                         uint64_t elapsed_ms, double fast_half,
                         double slow_half) {
  if (fast_lower <= 0.0 || slow_rate <= 0.0 || slow_half <= fast_half)
    return 0.0;
  if (mode == BISHFPM_SURGE_SHARE) {
    if (group_fast <= 0.0 || group_slow <= 0.0)
      return 0.0;
    return (fast_lower / group_fast) / (slow_rate / group_slow);
  }
  double factor = 1.0;
  if (elapsed_ms > 0) {
    const double ln2 = 0.693147180559945309417232121458176568;
    double df = -expm1(-(double)elapsed_ms * ln2 / fast_half);
    double ds = -expm1(-(double)elapsed_ms * ln2 / slow_half);
    if (df > 0.0 && ds > 0.0)
      factor = (slow_half * ds) / (fast_half * df);
  }
  return (fast_lower / slow_rate) * factor;
}

bool facet_burst_passes(double fast_lower, double slow_rate, double group_fast,
                        double group_slow, double min_burst_fraction) {
  if (fast_lower <= 0.0 || slow_rate <= 0.0 || group_fast <= 0.0 ||
      group_slow <= 0.0 || !isfinite(min_burst_fraction) ||
      min_burst_fraction <= 0.0 || min_burst_fraction > 1.0)
    return false;
  double sf = fast_lower / group_fast;
  double b = slow_rate / group_slow;
  if (b < 0.0)
    b = 0.0;
  /* always-on items (b ~ 1) have no headroom to distinguish a burst */
  if (b >= 1.0 - 1e-9 || sf <= b)
    return false;
  return sf >= b + min_burst_fraction * (1.0 - b);
}
