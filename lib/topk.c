#include "bishfpm_hash.h"
#include "bishfpm_rate.h"
#include "bishfpm_topk.h"
#include "internal.h"
#define PLUGIN_STORE_T bishfpm_topk_t
#define PLUGIN_ENTRY_T bishfpm_heap_entry_t
#define PLUGIN_SLOT_T bishfpm_slot_entry_t
#define PLUGIN_SLOTS(s) ((s)->slot_map_cap)
#define PLUGIN_HALF_LIFE(s) ((s)->half_life_ms)
#define PLUGIN_STR_POOL 1
#define PLUGIN_NO_PRUNE 1
#include "plugin_common.h"
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(((bishfpm_heap_entry_t *)0)->str_off) == sizeof(size_t),
               "topk string offset must hold full size_t pool range");

static size_t topk_str_init_cap(uint32_t k) {
  size_t per_slot = k < 2U ? 256U : 128U;
  return (size_t)k * per_slot;
}

size_t topk_max_bytes(uint32_t k, double half_life_ms, uint32_t width) {
  topk_layout_t layout;
  if (!topk_layout_configured(k, half_life_ms, width, &layout))
    return SIZE_MAX;
  size_t init_cap = topk_str_init_cap(k);
  size_t str_peak, total;
  if (!size_add(layout.str_bytes,
                layout.str_bytes > init_cap ? layout.str_bytes / 2 : 0,
                &str_peak) ||
      !size_add(sizeof(bishfpm_topk_t), layout.heap_bytes, &total) ||
      !size_add(total, layout.map_bytes, &total) ||
      !size_add(total, layout.sketch_bytes, &total) ||
      !size_add(total, str_peak, &total))
    return SIZE_MAX;
  return total;
}

static void topk_init(bishfpm_topk_t *topk, uint32_t k, double half_life_ms,
                      size_t slot_cap, bool arena_backed,
                      bishfpm_memory_budget_t *budget) {
  topk->k = k;
  topk->half_life_ms = half_life_ms;
  topk->slot_map_cap = slot_cap;
  topk->arena_backed = arena_backed;
  topk->budget = budget;
}

static bishfpm_topk_t *topk_new_impl(bishfpm_arena_t *a, uint32_t k,
                                     double half, uint32_t width, uint64_t seed,
                                     bishfpm_memory_budget_t *budget) {
  topk_layout_t layout;
  if (!topk_layout_configured(k, half, width, &layout))
    return NULL;
  uint8_t *saved = a ? a->beg : NULL;
  bishfpm_topk_t *topk = a ? bishfpm_alloc_array(a, bishfpm_topk_t, 1)
                           : memory_calloc(budget, 1, sizeof(*topk));
  if (!topk)
    return NULL;
  topk_init(topk, k, half, layout.slot_cap, a != NULL, a ? NULL : budget);
  topk->hash_seed = seed;
  topk->sketch_width = width;
  topk->str_max_cap = layout.str_bytes;
  topk->str_cap = a ? layout.str_bytes : topk_str_init_cap(k);

  topk->heap = a ? bishfpm_alloc_array(a, bishfpm_heap_entry_t, k)
                 : memory_calloc(budget, k, sizeof(bishfpm_heap_entry_t));
  topk->slot_map =
      a ? bishfpm_alloc_array(a, bishfpm_slot_entry_t, layout.slot_cap)
        : memory_calloc(budget, layout.slot_cap, sizeof(bishfpm_slot_entry_t));
  if (width)
    topk->sketch =
        a ? bishfpm_alloc_array(a, bishfpm_sketch_cell_t, width)
          : memory_calloc(budget, width, sizeof(bishfpm_sketch_cell_t));
  topk->str_pool = a ? bishfpm_alloc_array(a, char, topk->str_cap)
                     : memory_malloc(budget, topk->str_cap);
  if (!topk->heap || !topk->slot_map || (width && !topk->sketch) ||
      !topk->str_pool) {
    if (a)
      a->beg = saved;
    else
      bishfpm_topk_free(topk);
    return NULL;
  }
  return topk;
}

bishfpm_topk_t *topk_new_budget(uint32_t k, double half, uint32_t width,
                                uint64_t seed,
                                bishfpm_memory_budget_t *budget) {
  return topk_new_impl(NULL, k, half, width, seed, budget);
}

bishfpm_topk_t *bishfpm_topk_new_arena(bishfpm_arena_t *a, uint32_t k,
                                       double half) {
  return a ? topk_new_impl(a, k, half, 0, 0, NULL) : NULL;
}

bishfpm_topk_t *bishfpm_topk_new(uint32_t k, double half) {
  return topk_new_impl(NULL, k, half, 0, 0, NULL);
}

bishfpm_topk_t *bishfpm_topk_new_fss(uint32_t k, double half, uint32_t width,
                                     uint64_t seed) {
  return width ? topk_new_impl(NULL, k, half, width, seed, NULL) : NULL;
}

bishfpm_topk_t *bishfpm_topk_new_fss_arena(bishfpm_arena_t *a, uint32_t k,
                                           double half, uint32_t width,
                                           uint64_t seed) {
  return a && width ? topk_new_impl(a, k, half, width, seed, NULL) : NULL;
}

/* free top-k structure */
void bishfpm_topk_free(bishfpm_topk_t *topk) {
  if (!topk) {
    return;
  }
  if (!topk->arena_backed) {
    bishfpm_memory_budget_t *b = topk->budget;
    memory_free(b, topk->str_pool, topk->str_cap);
    memory_free(b, topk->sketch,
                (size_t)topk->sketch_width * sizeof(*topk->sketch));
    memory_free(b, topk->heap, (size_t)topk->k * sizeof(*topk->heap));
    memory_free(b, topk->slot_map,
                topk->slot_map_cap * sizeof(*topk->slot_map));
    memory_free(b, topk, sizeof(*topk));
  }
}

/* reset top-k state without reallocating */
void bishfpm_topk_reset(bishfpm_topk_t *topk) {
  if (!topk) {
    return;
  }
  memset(topk->heap, 0, topk->k * sizeof(bishfpm_heap_entry_t));
  memset(topk->slot_map, 0, topk->slot_map_cap * sizeof(bishfpm_slot_entry_t));
  topk->heap_size = 0;
  topk->str_used = 0;
  topk->str_live = 0;
  topk->max_time_ms = 0;
  topk->omitted_bound = 0;
  topk->sketch_total = 0;
  topk->history_started = false;
  if (topk->sketch)
    memset(topk->sketch, 0, topk->sketch_width * sizeof(*topk->sketch));
}

int bishfpm_topk_try_set_seed(bishfpm_topk_t *topk, uint64_t seed) {
  if (!topk ||
      (topk->sketch_width && topk->history_started && seed != topk->hash_seed))
    return 0;
  topk->hash_seed = seed;
  for (uint32_t i = 0; i < topk->heap_size; i++)
    topk->heap[i].hash = bishfpm_murmur3_64(
        topk->str_pool + topk->heap[i].str_off, topk->heap[i].length, seed);
  slot_map_rebuild(topk);
  return 1;
}

void bishfpm_topk_set_seed(bishfpm_topk_t *topk, uint64_t seed) {
  (void)bishfpm_topk_try_set_seed(topk, seed);
}

static size_t sketch_bucket(const bishfpm_topk_t *t, uint64_t hash) {
  return bishfpm_splitmix64(&hash) % t->sketch_width;
}

static double sketch_bound(const bishfpm_topk_t *t, uint64_t hash,
                           uint64_t now) {
  const bishfpm_sketch_cell_t *cell = &t->sketch[sketch_bucket(t, hash)];
  return decay_since(cell->count, cell->time_ms, now, t->half_life_ms);
}

static void sketch_record(bishfpm_topk_t *t, uint64_t hash, double upper,
                          uint64_t now) {
  bishfpm_sketch_cell_t *cell = &t->sketch[sketch_bucket(t, hash)];
  cell->count = fmax(
      upper, decay_since(cell->count, cell->time_ms, now, t->half_life_ms));
  cell->time_ms = now;
}

static void sift_slot_off_down(const bishfpm_heap_entry_t *heap,
                               bishfpm_slot_entry_t *slots, uint32_t n,
                               uint32_t i) {
  for (;;) {
    uint32_t largest = i;
    uint32_t left = 2U * i + 1U;
    uint32_t right = left + 1U;
    if (left < n && heap[slots[left].heap_idx].str_off >
                        heap[slots[largest].heap_idx].str_off)
      largest = left;
    if (right < n && heap[slots[right].heap_idx].str_off >
                         heap[slots[largest].heap_idx].str_off)
      largest = right;
    if (largest == i)
      break;
    uint32_t tmp = slots[i].heap_idx;
    slots[i].heap_idx = slots[largest].heap_idx;
    slots[largest].heap_idx = tmp;
    i = largest;
  }
}

/* compact live strings in place without ever permuting heap[] order; for
 * n <= 512 uses a stack index array, and for n > 512 borrows slot_map (always
 * >= 2*k entries) as scratch and returns true so caller rebuilds slot_map */
static bool topk_str_compact_range(bishfpm_topk_t *t, uint32_t start,
                                   uint32_t end) {
  if (end <= start) {
    t->str_used = 0;
    return false;
  }
  uint32_t n = end - start;
  if (n <= 512U) {
    uint16_t order[512];
    for (uint32_t i = 0; i < n; i++)
      order[i] = (uint16_t)(start + i);
    for (uint32_t gap = n / 2U; gap > 0; gap /= 2U) {
      for (uint32_t i = gap; i < n; i++) {
        uint16_t v = order[i];
        size_t off = t->heap[v].str_off;
        uint32_t j = i;
        while (j >= gap && t->heap[order[j - gap]].str_off > off) {
          order[j] = order[j - gap];
          j -= gap;
        }
        order[j] = v;
      }
    }
    size_t pos = 0;
    for (uint32_t i = 0; i < n; i++) {
      bishfpm_heap_entry_t *e = &t->heap[order[i]];
      size_t len = (size_t)e->length + 1U;
      if (e->str_off != pos) {
        memmove(t->str_pool + pos, t->str_pool + e->str_off, len);
        e->str_off = pos;
      }
      pos += len;
    }
    t->str_used = pos;
    return false;
  }
  bishfpm_slot_entry_t *scratch = t->slot_map;
  for (uint32_t i = 0; i < n; i++)
    scratch[i].heap_idx = start + i;
  for (uint32_t i = n / 2U; i > 0; i--)
    sift_slot_off_down(t->heap, scratch, n, i - 1U);
  for (uint32_t i = n; i > 1U; i--) {
    uint32_t tmp = scratch[0].heap_idx;
    scratch[0].heap_idx = scratch[i - 1U].heap_idx;
    scratch[i - 1U].heap_idx = tmp;
    sift_slot_off_down(t->heap, scratch, i - 1U, 0);
  }
  size_t pos = 0;
  for (uint32_t i = 0; i < n; i++) {
    bishfpm_heap_entry_t *e = &t->heap[scratch[i].heap_idx];
    size_t len = (size_t)e->length + 1U;
    if (e->str_off != pos) {
      memmove(t->str_pool + pos, t->str_pool + e->str_off, len);
      e->str_off = pos;
    }
    pos += len;
  }
  t->str_used = pos;
  return true;
}

/* grow str_pool to target capacity, compacting [start, heap_size) */
static bool topk_str_grow(bishfpm_topk_t *t, size_t target, uint32_t start,
                          bool speculative) {
  if (t->arena_backed || t->str_cap >= t->str_max_cap)
    return false;
  size_t new_cap = t->str_cap;
  while (new_cap < target && new_cap < t->str_max_cap) {
    if (new_cap > SIZE_MAX / 2) {
      new_cap = t->str_max_cap;
      break;
    }
    new_cap *= 2;
  }
  if (new_cap > t->str_max_cap)
    new_cap = t->str_max_cap;
  /* never burn budget denials on optional post-commit compaction growth */
  if (speculative && t->budget &&
      (t->budget->current > t->budget->limit ||
       new_cap > t->budget->limit - t->budget->current))
    return false;
  char *next = memory_malloc(t->budget, new_cap);
  if (!next)
    return false;
  size_t pos = 0;
  for (uint32_t i = start; i < t->heap_size; i++) {
    size_t len = (size_t)t->heap[i].length + 1;
    memcpy(next + pos, t->str_pool + t->heap[i].str_off, len);
    t->heap[i].str_off = pos;
    pos += len;
  }
  memory_free(t->budget, t->str_pool, t->str_cap);
  t->str_pool = next;
  t->str_cap = new_cap;
  t->str_used = pos;
  return true;
}

#define TOPK_BATCH_MAX 257U
#define TOPK_OVL_SMALL_CAP 256U
#define TOPK_OVL_LARGE_CAP 8192U

typedef struct {
  double rate;
  uint64_t hash;
  uint32_t slot; /* heap index + 1; 0 means empty */
  uint16_t length;
  int16_t cand; /* >= 0 if candidate in batch, -1 if untouched original */
} topk_ovl_slot_t;

typedef struct {
  uint32_t slot;
  bool resident;
} topk_sim_cand_t;

typedef struct {
  size_t bucket;
  double val;
} topk_sim_bucket_t;

typedef struct {
  const bishfpm_topk_t *t;
  uint64_t now;
  uint32_t heap_size;
  topk_ovl_slot_t *ovl;
  size_t ovl_cap;
  size_t ovl_count;
  topk_sim_cand_t *cstate;
  bool overflowed;
} topk_sim_heap_t;

static inline size_t ovl_hash(uint32_t slot, size_t mask) {
  uint32_t x = slot + 1U;
  x ^= x >> 16;
  x *= 0x7feb352dU;
  x ^= x >> 15;
  return (size_t)x & mask;
}

static topk_ovl_slot_t sim_get(const topk_sim_heap_t *sh, uint32_t slot) {
  uint32_t key = slot + 1U;
  size_t mask = sh->ovl_cap - 1U;
  size_t pos = ovl_hash(slot, mask);
  while (sh->ovl[pos].slot) {
    if (sh->ovl[pos].slot == key)
      return sh->ovl[pos];
    pos = (pos + 1U) & mask;
  }
  const bishfpm_heap_entry_t *e = &sh->t->heap[slot];
  return (topk_ovl_slot_t){item_rate(e, sh->now, sh->t->half_life_ms), e->hash,
                           key, e->length, -1};
}

static bool sim_set(topk_sim_heap_t *sh, uint32_t slot, topk_ovl_slot_t val) {
  uint32_t key = slot + 1U;
  val.slot = key;
  size_t mask = sh->ovl_cap - 1U;
  size_t pos = ovl_hash(slot, mask);
  while (sh->ovl[pos].slot) {
    if (sh->ovl[pos].slot == key) {
      sh->ovl[pos] = val;
      if (val.cand >= 0)
        sh->cstate[val.cand].slot = slot;
      return true;
    }
    pos = (pos + 1U) & mask;
  }
  if (sh->ovl_count * 10U >= sh->ovl_cap * 7U) {
    sh->overflowed = true;
    return false;
  }
  sh->ovl[pos] = val;
  sh->ovl_count++;
  if (val.cand >= 0)
    sh->cstate[val.cand].slot = slot;
  return true;
}

static uint32_t sim_min_child(const topk_sim_heap_t *sh, uint32_t hole,
                              double *out_rate) {
  uint32_t child = 2U * hole + 1U;
  double rate = sim_get(sh, child).rate;
  if (child + 1U < sh->heap_size) {
    double right = sim_get(sh, child + 1U).rate;
    if (right < rate) {
      child++;
      rate = right;
    }
  }
  *out_rate = rate;
  return child;
}

/* matches plugin_common.h heapify_down tie-breaking identically */
static void sim_heapify_down(topk_sim_heap_t *sh, uint32_t idx) {
  if (2U * idx + 1U >= sh->heap_size)
    return;
  topk_ovl_slot_t held = sim_get(sh, idx);
  double child_rate;
  uint32_t child = sim_min_child(sh, idx, &child_rate);
  if (!(child_rate < held.rate))
    return;
  uint32_t hole = idx;
  for (;;) {
    if (!sim_set(sh, hole, sim_get(sh, child)))
      return;
    hole = child;
    if (2U * hole + 1U >= sh->heap_size)
      break;
    child = sim_min_child(sh, hole, &child_rate);
    if (!(child_rate < held.rate))
      break;
  }
  sim_set(sh, hole, held);
}

/* matches plugin_common.h heapify_up tie-breaking identically */
static void sim_heapify_up(topk_sim_heap_t *sh, uint32_t idx) {
  if (!idx)
    return;
  uint32_t parent = (idx - 1U) / 2U;
  topk_ovl_slot_t held = sim_get(sh, idx);
  topk_ovl_slot_t pe = sim_get(sh, parent);
  if (!(held.rate < pe.rate))
    return;
  uint32_t hole = idx;
  for (;;) {
    if (!sim_set(sh, hole, pe))
      return;
    hole = parent;
    if (!hole)
      break;
    parent = (hole - 1U) / 2U;
    pe = sim_get(sh, parent);
    if (!(held.rate < pe.rate))
      break;
  }
  sim_set(sh, hole, held);
}

static double sim_sketch_get(const bishfpm_topk_t *t,
                             const topk_sim_bucket_t *sb, size_t sb_count,
                             size_t bucket, uint64_t now) {
  for (size_t i = 0; i < sb_count; i++) {
    if (sb[i].bucket == bucket)
      return sb[i].val;
  }
  const bishfpm_sketch_cell_t *c = &t->sketch[bucket];
  return decay_since(c->count, c->time_ms, now, t->half_life_ms);
}

static void sim_sketch_set(topk_sim_bucket_t *sb, size_t *sb_count,
                           size_t bucket, double val) {
  for (size_t i = 0; i < *sb_count; i++) {
    if (sb[i].bucket == bucket) {
      sb[i].val = val;
      return;
    }
  }
  if (*sb_count < TOPK_BATCH_MAX * 2U) {
    sb[*sb_count].bucket = bucket;
    sb[*sb_count].val = val;
    (*sb_count)++;
  }
}

static size_t topk_sim_batch_peak(const bishfpm_topk_t *t, topk_ovl_slot_t *ovl,
                                  size_t ovl_cap, topk_sim_cand_t *cstate,
                                  const size_t *lengths, const uint64_t *hashes,
                                  size_t count, double weight, uint64_t now) {
  memset(ovl, 0, ovl_cap * sizeof(ovl[0]));

  topk_sim_heap_t sh;
  memset(&sh, 0, sizeof(sh));
  sh.t = t;
  sh.now = now;
  sh.heap_size = t->heap_size;
  sh.ovl = ovl;
  sh.ovl_cap = ovl_cap;
  sh.cstate = cstate;

  for (size_t i = 0; i < count; i++) {
    if (cstate[i].resident) {
      uint32_t idx = cstate[i].slot;
      const bishfpm_heap_entry_t *e = &t->heap[idx];
      sim_set(&sh, idx,
              (topk_ovl_slot_t){item_rate(e, now, t->half_life_ms), e->hash,
                                idx + 1U, e->length, (int16_t)i});
    }
  }

  topk_sim_bucket_t sb[TOPK_BATCH_MAX * 2U];
  size_t sb_count = 0;
  double sim_total =
      t->sketch_width
          ? decay_since(t->sketch_total, t->max_time_ms, now, t->half_life_ms)
          : 0.0;
  double omitted =
      decay_since(t->omitted_bound, t->max_time_ms, now, t->half_life_ms);
  size_t cur_live = t->str_live;
  size_t peak_live = 0;

  for (size_t ci = 0; ci < count; ci++) {
    if (sh.overflowed) {
      size_t rem = cur_live;
      for (size_t j = ci; j < count; j++) {
        if (cstate[j].resident)
          continue;
        size_t need = lengths[j] + 1U;
        rem = (need < t->str_max_cap && rem <= t->str_max_cap - need)
                  ? rem + need
                  : t->str_max_cap;
      }
      if (rem > peak_live)
        peak_live = rem;
      break;
    }
    if (t->sketch_width && weight > DBL_MAX - sim_total)
      continue;
    if (cstate[ci].resident) {
      uint32_t idx = cstate[ci].slot;
      topk_ovl_slot_t e = sim_get(&sh, idx);
      if (weight > DBL_MAX - e.rate)
        continue;
      e.rate += weight;
      sim_set(&sh, idx, e);
      sim_heapify_down(&sh, idx);
      if (t->sketch_width)
        sim_total += weight;
      continue;
    }

    bool full = sh.heap_size == t->k;
    topk_ovl_slot_t root = {0};
    if (full)
      root = sim_get(&sh, 0);
    double minimum = full ? root.rate : 0.0;

    double err = 0.0;
    if (t->sketch_width) {
      size_t bucket = sketch_bucket(t, hashes[ci]);
      double alpha = sim_sketch_get(t, sb, sb_count, bucket, now);
      if (weight > DBL_MAX - alpha)
        continue;
      /* match fss_add admission predicate bit-for-bit */
      if (full && alpha + weight < minimum) {
        sim_sketch_set(sb, &sb_count, bucket, alpha + weight);
        sim_total += weight;
        continue;
      }
      err = alpha;
      if (full && bucket == sketch_bucket(t, root.hash))
        err = fmax(alpha, minimum);
      if (weight > DBL_MAX - err)
        continue;
      sim_total += weight;
    } else {
      err = full ? minimum : omitted;
      if (weight > DBL_MAX - err)
        continue;
    }

    size_t need = lengths[ci] + 1U;
    topk_ovl_slot_t next_entry = {err + weight, hashes[ci], 0,
                                  (uint16_t)lengths[ci], (int16_t)ci};
    if (full) {
      if (t->sketch_width) {
        size_t eb = sketch_bucket(t, root.hash);
        double cur_eb = sim_sketch_get(t, sb, sb_count, eb, now);
        if (minimum > cur_eb)
          sim_sketch_set(sb, &sb_count, eb, minimum);
      }
      if (root.cand >= 0)
        cstate[root.cand].resident = false;
      cur_live = cur_live >= (size_t)root.length + 1U
                     ? cur_live - ((size_t)root.length + 1U)
                     : 0;
      cur_live += need;
      cstate[ci].resident = true;
      sim_set(&sh, 0, next_entry);
      sim_heapify_down(&sh, 0);
    } else {
      uint32_t idx = sh.heap_size++;
      cur_live += need;
      cstate[ci].resident = true;
      sim_set(&sh, idx, next_entry);
      sim_heapify_up(&sh, idx);
    }
    if (cur_live > peak_live)
      peak_live = cur_live;
  }
  return peak_live;
}

/* size overlay for worst-case count * (heap_depth + 1) distinct slot writes
 * (<= 5140 for k <= 1M, count <= 257, fitting inside 8192 at 70% load) */
static size_t topk_ovl_cap_for(uint32_t heap_size, size_t count) {
  if (count <= 1U)
    return 0;
  size_t depth = 1U;
  for (uint32_t s = heap_size; s > 1U; s >>= 1)
    depth++;
  size_t max_writes = count * (depth + 1U);
  size_t cap = 64U;
  while (cap * 7U <= max_writes * 10U && cap < TOPK_OVL_LARGE_CAP)
    cap *= 2U;
  return cap;
}

size_t topk_reserve_scratch_bytes(uint32_t k, size_t max_candidates) {
  if (max_candidates > TOPK_BATCH_MAX)
    max_candidates = TOPK_BATCH_MAX;
  size_t cap = topk_ovl_cap_for(k, max_candidates);
  return cap > TOPK_OVL_SMALL_CAP ? cap * sizeof(topk_ovl_slot_t) : 0;
}

/* pre-commit capacity check using an exact sparse-overlay simulation of
 * t->heap so tie-breaking, intra-event evictions, FSS filtering, and per-step
 * replacement credits match topk_add_sized/fss_add without scanning k */
bool topk_str_reserve_batch(bishfpm_topk_t *t, const char *const *patterns,
                            const size_t *lengths, const uint64_t *hashes,
                            size_t count, double increment, uint64_t timestamp,
                            void *scratch, size_t scratch_bytes) {
  if (!t || !count || t->arena_backed || t->str_cap >= t->str_max_cap ||
      increment <= 0.0)
    return true;
  uint64_t now = effective_time(timestamp, t->max_time_ms);
  double weight = decay_since(increment, timestamp, now, t->half_life_ms);
  if (weight <= 0.0)
    return true;
  if (count > TOPK_BATCH_MAX)
    return topk_str_grow(t, t->str_max_cap, 0, false);

  topk_sim_cand_t cstate[TOPK_BATCH_MAX];
  bool any_missing = false;
  for (size_t i = 0; i < count; i++) {
    uint32_t idx = 0;
    bool res = slot_map_find(t, patterns[i], lengths[i], hashes[i], &idx);
    cstate[i].resident = res;
    cstate[i].slot = idx;
    if (!res)
      any_missing = true;
  }
  /* an all-resident batch never evicts or allocates pool bytes */
  if (!any_missing)
    return true;

  /* single non-resident candidate fast path avoids zeroing the overlay table */
  if (count == 1U) {
    bool full = t->heap_size == t->k;
    double minimum = full ? item_rate(&t->heap[0], now, t->half_life_ms) : 0.0;
    if (t->sketch_width) {
      double total =
          decay_since(t->sketch_total, t->max_time_ms, now, t->half_life_ms);
      if (weight > DBL_MAX - total)
        return true;
      double alpha = sketch_bound(t, hashes[0], now);
      if (weight > DBL_MAX - alpha)
        return true;
      if (full && alpha + weight < minimum)
        return true;
      double err = alpha;
      if (full &&
          sketch_bucket(t, hashes[0]) == sketch_bucket(t, t->heap[0].hash))
        err = fmax(alpha, minimum);
      if (weight > DBL_MAX - err)
        return true;
    } else {
      double err = full ? minimum
                        : decay_since(t->omitted_bound, t->max_time_ms, now,
                                      t->half_life_ms);
      if (weight > DBL_MAX - err)
        return true;
    }
    size_t need = lengths[0] + 1U;
    size_t base = full ? (t->str_live >= (size_t)t->heap[0].length + 1U
                              ? t->str_live - ((size_t)t->heap[0].length + 1U)
                              : 0)
                       : t->str_live;
    size_t peak = (need < t->str_max_cap && base <= t->str_max_cap - need)
                      ? base + need
                      : t->str_max_cap;
    if (peak <= t->str_cap)
      return true;
    return topk_str_grow(t, peak, 0, false);
  }

  size_t ovl_cap = topk_ovl_cap_for(t->heap_size, count);
  topk_ovl_slot_t small_ovl[TOPK_OVL_SMALL_CAP];
  topk_ovl_slot_t *ovl = small_ovl;
  if (ovl_cap > TOPK_OVL_SMALL_CAP) {
    if (scratch && scratch_bytes >= ovl_cap * sizeof(topk_ovl_slot_t)) {
      ovl = (topk_ovl_slot_t *)scratch;
    } else {
      ovl_cap = TOPK_OVL_SMALL_CAP;
    }
  }
  size_t peak_live = topk_sim_batch_peak(t, ovl, ovl_cap, cstate, lengths,
                                         hashes, count, weight, now);

  if (peak_live > t->str_max_cap)
    peak_live = t->str_max_cap;
  if (peak_live <= t->str_cap)
    return true;
  return topk_str_grow(t, peak_live, 0, false);
}

/* ensure str_pool can hold need bytes before mutating store state */
static bool topk_str_prepare(bishfpm_topk_t *t, size_t need, bool drop_root) {
  if (t->str_used + need <= t->str_cap)
    return true;
  uint32_t start = drop_root ? 1 : 0;
  size_t live = (drop_root && t->heap_size)
                    ? t->str_live - ((size_t)t->heap[0].length + 1)
                    : t->str_live;
  if (live + need > t->str_max_cap)
    return false;
  bool must_grow = live + need > t->str_cap;
  bool want_grow = !t->arena_backed && t->str_cap < t->str_max_cap &&
                   (must_grow || live + need > (t->str_cap * 3U) / 4U);
  if (want_grow && topk_str_grow(t, live + need, start, !must_grow))
    return true;
  return !must_grow;
}

static bool topk_write_identity(bishfpm_topk_t *t, uint32_t idx, bool replacing,
                                const char *pattern, size_t length,
                                uint64_t hash) {
  size_t old_need = replacing ? (size_t)t->heap[0].length + 1 : 0;
  size_t need = length + 1;
  bool compacted = false;
  if (t->str_used + need > t->str_cap) {
    uint32_t start = replacing ? 1 : 0;
    uint32_t end = replacing ? t->heap_size : idx;
    compacted = topk_str_compact_range(t, start, end);
  }
  bishfpm_heap_entry_t *entry = &t->heap[idx];
  entry->str_off = t->str_used;
  memcpy(t->str_pool + t->str_used, pattern, length);
  t->str_pool[t->str_used + length] = '\0';
  t->str_used += need;
  t->str_live = t->str_live - old_need + need;
  entry->length = (uint16_t)length;
  entry->hash = hash;
  return compacted;
}

static void topk_finish_resident(bishfpm_topk_t *t, uint32_t idx, double rate,
                                 double weight, uint64_t now,
                                 topk_result_t *r) {
  bishfpm_heap_entry_t *entry = &t->heap[idx];
  entry->error =
      decay_since(entry->error, entry->last_time_ms, now, t->half_life_ms);
  entry->rate = rate + weight;
  entry->last_time_ms = now;
  r->present = r->was_present = true;
  r->upper = entry->rate;
  r->lower = fmax(0, entry->rate - entry->error);
  r->error = r->upper - r->lower;
  heapify_down(t, idx, now);
}

static void topk_commit_entry(bishfpm_topk_t *t, bool replacing,
                              const char *pattern, size_t length, uint64_t hash,
                              double error, double weight, uint64_t now,
                              topk_result_t *r) {
  uint32_t idx;
  if (replacing) {
    slot_map_remove(t, 0);
    idx = 0;
  } else {
    idx = t->heap_size++;
  }
  bool compacted =
      topk_write_identity(t, idx, replacing, pattern, length, hash);
  bishfpm_heap_entry_t *entry = &t->heap[idx];
  entry->rate = error + weight;
  entry->error = error;
  entry->last_time_ms = now;
  r->present = true;
  r->replaced = replacing;
  r->upper = entry->rate;
  r->lower = fmax(0, r->upper - error);
  r->error = r->upper - r->lower;
  if (compacted)
    slot_map_rebuild(t);
  else
    slot_map_set(t, hash, idx);
  if (replacing)
    heapify_down(t, idx, now);
  else
    heapify_up(t, idx, now);
}

/* Same bucket-history invariants and staged guards as numeric FSS. */
static topk_result_t fss_add(bishfpm_topk_t *t, const char *pattern,
                             size_t length, double increment,
                             uint64_t timestamp) {
  topk_result_t r = {0};
  uint64_t now = effective_time(timestamp, t->max_time_ms);
  uint64_t hash = bishfpm_murmur3_64(pattern, length, t->hash_seed);
  double weight = decay_since(increment, timestamp, now, t->half_life_ms);
  double total =
      decay_since(t->sketch_total, t->max_time_ms, now, t->half_life_ms);
  if (weight > DBL_MAX - total)
    return r;
  uint32_t idx;
  bool present = slot_map_find(t, pattern, length, hash, &idx);
  bool full = t->heap_size == t->k;
  double alpha = present ? 0 : sketch_bound(t, hash, now);
  double minimum =
      full && !present ? item_rate(&t->heap[0], now, t->half_life_ms) : 0;
  double error = alpha;
  double rate = present ? item_rate(&t->heap[idx], now, t->half_life_ms) : 0;
  if (!present && full && alpha + weight >= minimum &&
      sketch_bucket(t, hash) == sketch_bucket(t, t->heap[0].hash))
    error = fmax(alpha, minimum);
  if (weight > DBL_MAX - (present ? rate : error))
    return r;
  if (!present && !(full && alpha + weight < minimum)) {
    if (!topk_str_prepare(t, length + 1, full))
      return r;
  }
  t->omitted_bound =
      decay_since(t->omitted_bound, t->max_time_ms, now, t->half_life_ms);
  t->max_time_ms = now;
  t->sketch_total = total + weight;
  t->history_started = true;
  r.accepted = true;
  r.hash = hash;
  r.time_ms = now;
  if (present) {
    topk_finish_resident(t, idx, rate, weight, now, &r);
    return r;
  }
  if (full && alpha + weight < minimum) {
    bishfpm_sketch_cell_t *cell = &t->sketch[sketch_bucket(t, hash)];
    cell->count = alpha + weight;
    cell->time_ms = now;
    r.upper = r.error = cell->count;
    return r;
  }
  if (full)
    sketch_record(t, t->heap[0].hash, minimum, now);
  topk_commit_entry(t, full, pattern, length, hash, error, weight, now, &r);
  return r;
}

/* add item with increment/weight */
topk_result_t topk_add_result(bishfpm_topk_t *topk, const char *pattern,
                              double increment, uint64_t now_ms) {
  topk_result_t result = {0};
  if (!topk || !pattern || !pattern[0] || !isfinite(increment) ||
      increment < 0.0)
    return result;
  size_t length = strnlen(pattern, BISHFPM_TOPK_MAX_STR);
  if (length >= BISHFPM_TOPK_MAX_STR)
    return result;
  return topk_add_sized(topk, pattern, length, increment, now_ms);
}

/* The engine supplies a validated canonical pattern and its known length. */
topk_result_t topk_add_sized(bishfpm_topk_t *topk, const char *pattern,
                             size_t length, double increment, uint64_t now_ms) {
  topk_result_t result = {0};
  if (increment == 0.0)
    return topk_query_result(topk, pattern, now_ms);
  if (topk->sketch_width)
    return fss_add(topk, pattern, length, increment, now_ms);
  uint64_t event_time = now_ms;
  now_ms = effective_time(now_ms, topk->max_time_ms);
  /* Stage clock and history changes until the count can be represented. */
  double omitted_bound = decay_since(topk->omitted_bound, topk->max_time_ms,
                                     now_ms, topk->half_life_ms);
  double weight =
      decay_since(increment, event_time, now_ms, topk->half_life_ms);
  uint64_t hash = bishfpm_murmur3_64(pattern, length, topk->hash_seed);
  result.time_ms = now_ms;
  result.hash = hash;
  uint32_t idx;
  if (slot_map_find(topk, pattern, length, hash, &idx)) {
    result.was_present = true;
    double decayed = item_rate(&topk->heap[idx], now_ms, topk->half_life_ms);
    if (weight > DBL_MAX - decayed)
      return result;
    topk->omitted_bound = omitted_bound;
    topk->max_time_ms = now_ms;
    result.accepted = true;
    topk_finish_resident(topk, idx, decayed, weight, now_ms, &result);
    return result;
  }
  bool replacing = topk->heap_size == topk->k;
  double admission = replacing
                         ? item_rate(&topk->heap[0], now_ms, topk->half_life_ms)
                         : omitted_bound;
  if (weight > DBL_MAX - admission)
    return result;
  if (!topk_str_prepare(topk, length + 1, replacing))
    return result;
  topk->omitted_bound = omitted_bound;
  topk->max_time_ms = now_ms;
  result.accepted = true;
  topk_commit_entry(topk, replacing, pattern, length, hash, admission, weight,
                    now_ms, &result);
  return result;
}

double bishfpm_topk_add_weight(bishfpm_topk_t *topk, const char *pattern,
                               double increment, uint64_t now_ms) {
  return topk_add_result(topk, pattern, increment, now_ms).upper;
}

double bishfpm_topk_add(bishfpm_topk_t *topk, const char *pattern,
                        uint32_t increment, uint64_t now_ms) {
  return bishfpm_topk_add_weight(topk, pattern, increment, now_ms);
}

/* update item in top-k heap (increment 1) */
double bishfpm_topk_update(bishfpm_topk_t *topk, const char *pattern,
                           uint64_t now_ms) {
  return bishfpm_topk_add(topk, pattern, 1, now_ms);
}

topk_result_t topk_query_result(const bishfpm_topk_t *topk, const char *pattern,
                                uint64_t now_ms) {
  topk_result_t result = {0};
  if (!topk || !pattern || !pattern[0])
    return result;
  size_t length = strnlen(pattern, BISHFPM_TOPK_MAX_STR);
  if (length >= BISHFPM_TOPK_MAX_STR)
    return result;
  result.time_ms = effective_time(now_ms, topk->max_time_ms);
  result.hash = bishfpm_murmur3_64(pattern, length, topk->hash_seed);
  uint32_t idx;
  if (!slot_map_find(topk, pattern, length, result.hash, &idx)) {
    if (topk->sketch_width)
      result.upper = result.error =
          sketch_bound(topk, result.hash, result.time_ms);
    return result;
  }
  const bishfpm_heap_entry_t *item = &topk->heap[idx];
  result.present = result.was_present = true;
  result.upper = item_rate(item, result.time_ms, topk->half_life_ms);
  result.lower =
      decay_since(fmax(0, item->rate - item->error), item->last_time_ms,
                  result.time_ms, topk->half_life_ms);
  result.error = result.upper - result.lower;
  return result;
}

int bishfpm_topk_bounds(const bishfpm_topk_t *topk, const char *pattern,
                        uint64_t now, bishfpm_topk_bounds_t *out) {
  if (!topk || !pattern || !out || !pattern[0] ||
      strnlen(pattern, BISHFPM_TOPK_MAX_STR) >= BISHFPM_TOPK_MAX_STR)
    return 0;
  topk_result_t r = topk_query_result(topk, pattern, now);
  *out = (bishfpm_topk_bounds_t){r.lower, r.upper, r.error, r.present,
                                 r.present || topk->sketch_width != 0};
  return 1;
}

double bishfpm_topk_query_lower(bishfpm_topk_t *topk, const char *pattern,
                                uint64_t now_ms) {
  return topk_query_result(topk, pattern, now_ms).lower;
}

double bishfpm_topk_query(bishfpm_topk_t *topk, const char *pattern,
                          uint64_t now_ms) {
  return topk_query_result(topk, pattern, now_ms).upper;
}

/* query current minimum rate in top-k heap */
double bishfpm_topk_min_rate(const bishfpm_topk_t *topk, uint64_t now_ms) {
  if (!topk || topk->heap_size == 0) {
    return 0.0;
  }
  if (now_ms < topk->max_time_ms)
    now_ms = topk->max_time_ms;
  return item_rate(&topk->heap[0], now_ms, topk->half_life_ms);
}

/* get number of active items in heap */
uint32_t bishfpm_topk_count(const bishfpm_topk_t *topk) {
  return topk ? topk->heap_size : 0;
}

size_t bishfpm_topk_storage_bytes(const bishfpm_topk_t *topk) {
  return topk ? sizeof(*topk) + topk->k * sizeof(*topk->heap) +
                    topk->slot_map_cap * sizeof(*topk->slot_map) +
                    topk->sketch_width * sizeof(*topk->sketch) + topk->str_cap
              : 0;
}

/* prune stale entries whose rate is below min_rate */
size_t bishfpm_topk_prune(bishfpm_topk_t *topk, uint64_t now_ms,
                          double min_rate) {
  if (!topk || topk->heap_size == 0) {
    return 0;
  }

  if (!isfinite(min_rate) || min_rate <= 0)
    return 0;
  if (now_ms < topk->max_time_ms)
    now_ms = topk->max_time_ms;
  topk->omitted_bound = bishfpm_rate_decay(
      topk->omitted_bound, now_ms - topk->max_time_ms, topk->half_life_ms);
  topk->sketch_total = bishfpm_rate_decay(
      topk->sketch_total, now_ms - topk->max_time_ms, topk->half_life_ms);
  topk->max_time_ms = now_ms;
  size_t pruned = 0;
  uint32_t i = 0;
  while (i < topk->heap_size) {
    double r = item_rate(&topk->heap[i], now_ms, topk->half_life_ms);
    if (r < min_rate) {
      if (r > topk->omitted_bound)
        topk->omitted_bound = r;
      if (topk->sketch_width)
        sketch_record(topk, topk->heap[i].hash, r, now_ms);
      /* move last element into this position */
      uint32_t last = topk->heap_size - 1;
      if (i != last) {
        copy_entry(&topk->heap[i], &topk->heap[last]);
      }
      topk->heap_size--;
      pruned++;
    } else {
      i++;
    }
  }

  if (!pruned)
    return 0;
  topk_str_compact_range(topk, 0, topk->heap_size);
  topk->str_live = topk->str_used;
  slot_map_rebuild(topk);
  for (uint32_t j = topk->heap_size / 2; j > 0; j--)
    heapify_down(topk, j - 1, now_ms);
  return pruned;
}

/* comparator for sorting heap items descending by decayed rate */
static int cmp_heap_items_desc(const void *a, const void *b) {
  const bishfpm_topk_item_t *ia = (const bishfpm_topk_item_t *)a;
  const bishfpm_topk_item_t *ib = (const bishfpm_topk_item_t *)b;
  if (ia->rate > ib->rate) {
    return -1;
  }
  if (ia->rate < ib->rate) {
    return 1;
  }
  return strcmp(ia->pattern, ib->pattern);
}

/* get current top-k items sorted by rate descending */
size_t bishfpm_topk_get_top(bishfpm_topk_t *topk, uint64_t now_ms,
                            bishfpm_topk_item_t *out_items, size_t max_items) {
  if (!topk || !out_items || max_items == 0 || topk->heap_size == 0) {
    return 0;
  }

  if (now_ms < topk->max_time_ms)
    now_ms = topk->max_time_ms;
  bishfpm_topk_item_t *all =
      malloc(topk->heap_size * sizeof(bishfpm_topk_item_t));
  if (!all) {
    return 0;
  }

  for (size_t i = 0; i < topk->heap_size; i++) {
    memset(&all[i], 0, sizeof(all[i]));
    memcpy(all[i].pattern, topk->str_pool + topk->heap[i].str_off,
           (size_t)topk->heap[i].length + 1);
    all[i].rate = item_rate(&topk->heap[i], now_ms, topk->half_life_ms);
    all[i].error = decay_since(topk->heap[i].error, topk->heap[i].last_time_ms,
                               now_ms, topk->half_life_ms);
    all[i].last_time_ms = now_ms;
  }

  qsort(all, topk->heap_size, sizeof(bishfpm_topk_item_t), cmp_heap_items_desc);

  size_t count = topk->heap_size < max_items ? topk->heap_size : max_items;
  memcpy(out_items, all, count * sizeof(bishfpm_topk_item_t));
  free(all);

  return count;
}
