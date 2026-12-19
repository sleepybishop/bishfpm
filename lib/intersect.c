#include "intersect.h"
#include <stdlib.h>
#include <string.h>

#define INTERSECT_MAX_CAP 512U
#define INTERSECT_MAX_WORDS 8U
#define INTERSECT_INIT_INV_CAP 256U

typedef struct {
  uint64_t hash;
  uint16_t offset;
  uint16_t length;
} intersect_item_t;

typedef struct {
  uint64_t pattern_hash;
  uint64_t last_seen_ms;
  double last_store_lower;
  double inherited_lower;
  uint32_t str_off;
  uint32_t items_off;
  uint16_t item_count;
  uint16_t pattern_len;
  bool occupied;
  bool genitor_covered;
} intersect_slot_t;

typedef struct {
  uint64_t hash;
  uint32_t slot_idx; /* stored as slot + 1; 0 means empty */
} intersect_map_entry_t;

struct intersect_index {
  bishfpm_memory_budget_t *budget;
  uint32_t capacity;
  uint32_t count;
  uint32_t words;
  uint32_t map_cap;
  uint32_t inv_cap;
  uint32_t inv_max_cap;
  uint32_t inv_count;
  uint16_t max_item_count;
  uint64_t hash_seed;
  size_t current_bytes;
  char *str_pool;
  size_t str_cap;
  size_t str_used;
  size_t str_max_cap;
  intersect_item_t *items_pool;
  size_t items_cap;
  size_t items_used;
  size_t items_max_cap;
  intersect_slot_t *slots;
  intersect_map_entry_t *slot_map;
  uint64_t *inv_hashes;
  uint64_t *inv_bits;
};

static inline unsigned ctz64(uint64_t v) {
#if defined(__GNUC__) || defined(__clang__)
  return (unsigned)__builtin_ctzll(v);
#else
  unsigned n = 0;
  while ((v & 1ULL) == 0) {
    v >>= 1;
    n++;
  }
  return n;
#endif
}

typedef struct {
  uint32_t words;
  size_t map_cap;
  size_t str_init;
  size_t str_max;
  size_t items_init;
  size_t items_max;
  size_t inv_init;
  size_t inv_max;
} intersect_layout_t;

static bool compute_layout(uint32_t capacity, uint32_t max_order,
                           intersect_layout_t *l) {
  if (!capacity || capacity > INTERSECT_MAX_CAP || !max_order)
    return false;
  l->words = (capacity + 63U) / 64U;
  l->map_cap = next_pow2((size_t)capacity * 2);

  /* cap pools at generous per-slot averages while always fitting max-size
   * patterns; powers of two keep doubling peak <= 1.5x max */
  size_t str_raw = (size_t)capacity * BISHFPM_MAX_PATTERN_LEN;
  size_t str_scaled = (size_t)capacity * 512U;
  if (str_scaled < (size_t)BISHFPM_MAX_PATTERN_LEN * 2U)
    str_scaled = (size_t)BISHFPM_MAX_PATTERN_LEN * 2U;
  size_t str_max = str_scaled < str_raw ? str_scaled : str_raw;
  if (str_max < BISHFPM_MAX_PATTERN_LEN)
    str_max = BISHFPM_MAX_PATTERN_LEN;
  l->str_max = next_pow2(str_max);

  size_t str_init = (size_t)capacity * 64U;
  if (str_init < BISHFPM_MAX_PATTERN_LEN)
    str_init = BISHFPM_MAX_PATTERN_LEN;
  l->str_init = next_pow2(str_init);
  if (l->str_init > l->str_max)
    l->str_init = l->str_max;

  size_t items_raw = (size_t)capacity * max_order;
  size_t items_scaled = (size_t)capacity * 16U;
  if (items_scaled < (size_t)max_order * 2U)
    items_scaled = (size_t)max_order * 2U;
  size_t items_max = items_scaled < items_raw ? items_scaled : items_raw;
  if (items_max < max_order)
    items_max = max_order;
  l->items_max = next_pow2(items_max);

  size_t items_init = (size_t)capacity * 4U;
  if (items_init < max_order)
    items_init = max_order;
  if (items_init < 128U)
    items_init = 128U;
  l->items_init = next_pow2(items_init);
  if (l->items_init > l->items_max)
    l->items_init = l->items_max;

  l->inv_max = next_pow2(l->items_max * 2U);
  if (l->inv_max < INTERSECT_INIT_INV_CAP)
    l->inv_max = INTERSECT_INIT_INV_CAP;
  l->inv_init = INTERSECT_INIT_INV_CAP;
  if (l->inv_init > l->inv_max)
    l->inv_init = l->inv_max;

  return l->map_cap && l->str_max && l->items_max && l->inv_max;
}

size_t intersect_max_bytes(uint32_t capacity, uint32_t max_order) {
  if (!capacity)
    return 0;
  intersect_layout_t l;
  if (!compute_layout(capacity, max_order, &l))
    return SIZE_MAX;
  size_t slots_b, map_b, inv_entry_b, inv_b, inv_peak;
  size_t str_peak, items_b, items_peak, total;
  inv_entry_b = sizeof(uint64_t) * (1U + l.words);
  if (!size_mul(capacity, sizeof(intersect_slot_t), &slots_b) ||
      !size_mul(l.map_cap, sizeof(intersect_map_entry_t), &map_b) ||
      !size_mul(l.inv_max, inv_entry_b, &inv_b) ||
      !size_add(inv_b, l.inv_max > l.inv_init ? inv_b / 2 : 0, &inv_peak) ||
      !size_add(l.str_max, l.str_max > l.str_init ? l.str_max / 2 : 0,
                &str_peak) ||
      !size_mul(l.items_max, sizeof(intersect_item_t), &items_b) ||
      !size_add(items_b, l.items_max > l.items_init ? items_b / 2 : 0,
                &items_peak) ||
      !size_add(sizeof(intersect_index_t), slots_b, &total) ||
      !size_add(total, map_b, &total) || !size_add(total, inv_peak, &total) ||
      !size_add(total, str_peak, &total) ||
      !size_add(total, items_peak, &total))
    return SIZE_MAX;
  return total;
}

intersect_index_t *intersect_new(uint32_t capacity, uint32_t max_order,
                                 uint64_t hash_seed,
                                 bishfpm_memory_budget_t *budget) {
  intersect_layout_t l;
  if (!compute_layout(capacity, max_order, &l))
    return NULL;
  intersect_index_t *idx = memory_calloc(budget, 1, sizeof(*idx));
  if (!idx)
    return NULL;
  idx->budget = budget;
  idx->capacity = capacity;
  idx->words = l.words;
  idx->map_cap = (uint32_t)l.map_cap;
  idx->inv_cap = (uint32_t)l.inv_init;
  idx->inv_max_cap = (uint32_t)l.inv_max;
  idx->str_cap = l.str_init;
  idx->str_max_cap = l.str_max;
  idx->items_cap = l.items_init;
  idx->items_max_cap = l.items_max;
  idx->hash_seed = hash_seed;
  idx->current_bytes = sizeof(*idx);

  idx->slots = memory_calloc(budget, capacity, sizeof(intersect_slot_t));
  idx->slot_map =
      memory_calloc(budget, l.map_cap, sizeof(intersect_map_entry_t));
  idx->inv_hashes = memory_calloc(budget, l.inv_init, sizeof(uint64_t));
  idx->inv_bits = memory_calloc(budget, l.inv_init * l.words, sizeof(uint64_t));
  idx->str_pool = memory_malloc(budget, l.str_init);
  idx->items_pool =
      memory_calloc(budget, l.items_init, sizeof(intersect_item_t));
  if (!idx->slots || !idx->slot_map || !idx->inv_hashes || !idx->inv_bits ||
      !idx->str_pool || !idx->items_pool) {
    memory_free(budget, idx->items_pool,
                l.items_init * sizeof(intersect_item_t));
    memory_free(budget, idx->str_pool, l.str_init);
    memory_free(budget, idx->inv_bits, l.inv_init * l.words * sizeof(uint64_t));
    memory_free(budget, idx->inv_hashes, l.inv_init * sizeof(uint64_t));
    memory_free(budget, idx->slot_map,
                l.map_cap * sizeof(intersect_map_entry_t));
    memory_free(budget, idx->slots, capacity * sizeof(intersect_slot_t));
    memory_free(budget, idx, sizeof(*idx));
    return NULL;
  }
  idx->current_bytes += (size_t)capacity * sizeof(intersect_slot_t) +
                        l.map_cap * sizeof(intersect_map_entry_t) +
                        l.inv_init * (1U + l.words) * sizeof(uint64_t) +
                        l.str_init + l.items_init * sizeof(intersect_item_t);
  return idx;
}

void intersect_free(intersect_index_t *idx) {
  if (!idx)
    return;
  memory_free(idx->budget, idx->items_pool,
              idx->items_cap * sizeof(intersect_item_t));
  memory_free(idx->budget, idx->str_pool, idx->str_cap);
  memory_free(idx->budget, idx->inv_bits,
              (size_t)idx->inv_cap * idx->words * sizeof(uint64_t));
  memory_free(idx->budget, idx->inv_hashes,
              (size_t)idx->inv_cap * sizeof(uint64_t));
  memory_free(idx->budget, idx->slot_map,
              (size_t)idx->map_cap * sizeof(intersect_map_entry_t));
  memory_free(idx->budget, idx->slots,
              (size_t)idx->capacity * sizeof(intersect_slot_t));
  memory_free(idx->budget, idx, sizeof(*idx));
}

size_t intersect_current_bytes(const intersect_index_t *idx) {
  return idx ? idx->current_bytes : 0;
}

static inline bool bits_empty(const uint64_t *bits, uint32_t words) {
  uint64_t acc = 0;
  for (uint32_t w = 0; w < words; w++)
    acc |= bits[w];
  return acc == 0;
}

static inline uint32_t slot_pool_off(const intersect_slot_t *s, bool is_items) {
  return is_items ? s->items_off : s->str_off;
}

static inline size_t slot_pool_len(const intersect_slot_t *s, bool is_items) {
  return is_items ? (size_t)s->item_count : (size_t)s->pattern_len + 1U;
}

static inline void slot_pool_set_off(intersect_slot_t *s, bool is_items,
                                     uint32_t off) {
  if (is_items)
    s->items_off = off;
  else
    s->str_off = off;
}

/* compact string or items pool in place by sorting occupied slots by offset */
static void pool_compact(intersect_index_t *idx, bool is_items) {
  uint16_t order[INTERSECT_MAX_CAP];
  size_t n = 0;
  for (uint32_t s = 0; s < idx->capacity; s++) {
    if (idx->slots[s].occupied)
      order[n++] = (uint16_t)s;
  }
  for (size_t gap = n / 2; gap > 0; gap /= 2) {
    for (size_t i = gap; i < n; i++) {
      uint16_t v = order[i];
      uint32_t off = slot_pool_off(&idx->slots[v], is_items);
      size_t j = i;
      while (j >= gap &&
             slot_pool_off(&idx->slots[order[j - gap]], is_items) > off) {
        order[j] = order[j - gap];
        j -= gap;
      }
      order[j] = v;
    }
  }
  size_t elem = is_items ? sizeof(intersect_item_t) : 1U;
  char *base = is_items ? (char *)idx->items_pool : idx->str_pool;
  size_t pos = 0;
  for (size_t i = 0; i < n; i++) {
    intersect_slot_t *s = &idx->slots[order[i]];
    size_t len = slot_pool_len(s, is_items);
    uint32_t off = slot_pool_off(s, is_items);
    if (off != pos) {
      memmove(base + pos * elem, base + (size_t)off * elem, len * elem);
      slot_pool_set_off(s, is_items, (uint32_t)pos);
    }
    pos += len;
  }
  if (is_items)
    idx->items_used = pos;
  else
    idx->str_used = pos;
}

static bool pool_grow(intersect_index_t *idx, bool is_items,
                      size_t min_needed) {
  size_t *cap = is_items ? &idx->items_cap : &idx->str_cap;
  size_t max_cap = is_items ? idx->items_max_cap : idx->str_max_cap;
  if (*cap >= max_cap)
    return false;
  size_t new_cap = *cap;
  while (new_cap < min_needed && new_cap < max_cap)
    new_cap *= 2;
  if (new_cap > max_cap)
    new_cap = max_cap;
  if (new_cap < min_needed)
    return false;
  size_t elem = is_items ? sizeof(intersect_item_t) : 1U;
  char *next = is_items ? memory_calloc(idx->budget, new_cap, elem)
                        : memory_malloc(idx->budget, new_cap);
  if (!next)
    return false;
  char *old_base = is_items ? (char *)idx->items_pool : idx->str_pool;
  size_t pos = 0;
  for (uint32_t s = 0; s < idx->capacity; s++) {
    intersect_slot_t *slot = &idx->slots[s];
    if (!slot->occupied)
      continue;
    size_t len = slot_pool_len(slot, is_items);
    uint32_t off = slot_pool_off(slot, is_items);
    memcpy(next + pos * elem, old_base + (size_t)off * elem, len * elem);
    slot_pool_set_off(slot, is_items, (uint32_t)pos);
    pos += len;
  }
  size_t old_b = *cap * elem;
  size_t new_b = new_cap * elem;
  memory_free(idx->budget, old_base, old_b);
  idx->current_bytes = idx->current_bytes - old_b + new_b;
  if (is_items) {
    idx->items_pool = (intersect_item_t *)next;
    idx->items_used = pos;
  } else {
    idx->str_pool = next;
    idx->str_used = pos;
  }
  *cap = new_cap;
  return true;
}

static bool inv_grow(intersect_index_t *idx) {
  if (!idx->inv_cap || idx->inv_cap >= idx->inv_max_cap)
    return false;
  size_t new_cap = (size_t)idx->inv_cap * 2;
  if (new_cap > idx->inv_max_cap)
    new_cap = idx->inv_max_cap;
  if (!new_cap)
    return false;
  uint64_t *new_hashes = memory_calloc(idx->budget, new_cap, sizeof(uint64_t));
  if (!new_hashes)
    return false;
  uint64_t *new_bits =
      memory_calloc(idx->budget, new_cap * idx->words, sizeof(uint64_t));
  if (!new_bits) {
    memory_free(idx->budget, new_hashes, new_cap * sizeof(uint64_t));
    return false;
  }
  size_t mask = new_cap - 1;
  uint32_t words = idx->words;
  for (uint32_t i = 0; i < idx->inv_cap; i++) {
    const uint64_t *src = &idx->inv_bits[(size_t)i * words];
    if (bits_empty(src, words))
      continue;
    uint64_t h = idx->inv_hashes[i];
    size_t pos = (size_t)(h & mask);
    while (!bits_empty(&new_bits[pos * words], words))
      pos = (pos + 1) & mask;
    new_hashes[pos] = h;
    memcpy(&new_bits[pos * words], src, words * sizeof(uint64_t));
  }
  size_t old_bytes = (size_t)idx->inv_cap * (1U + words) * sizeof(uint64_t);
  size_t new_bytes = new_cap * (1U + words) * sizeof(uint64_t);
  memory_free(idx->budget, idx->inv_bits,
              (size_t)idx->inv_cap * words * sizeof(uint64_t));
  memory_free(idx->budget, idx->inv_hashes,
              (size_t)idx->inv_cap * sizeof(uint64_t));
  idx->inv_hashes = new_hashes;
  idx->inv_bits = new_bits;
  idx->inv_cap = (uint32_t)new_cap;
  idx->current_bytes = idx->current_bytes - old_bytes + new_bytes;
  return true;
}

static bool inv_set_bit(intersect_index_t *idx, uint64_t item_hash,
                        uint32_t slot_idx) {
  uint32_t words = idx->words;
  size_t mask = (size_t)idx->inv_cap - 1;
  size_t pos = (size_t)(item_hash & mask);
  while (!bits_empty(&idx->inv_bits[pos * words], words)) {
    if (idx->inv_hashes[pos] == item_hash) {
      idx->inv_bits[pos * words + (slot_idx >> 6)] |= (1ULL << (slot_idx & 63));
      return true;
    }
    pos = (pos + 1) & mask;
  }
  if ((size_t)(idx->inv_count + 1) * 2 > idx->inv_cap) {
    if (!inv_grow(idx))
      return false;
    mask = (size_t)idx->inv_cap - 1;
    pos = (size_t)(item_hash & mask);
    while (!bits_empty(&idx->inv_bits[pos * words], words))
      pos = (pos + 1) & mask;
  }
  idx->inv_hashes[pos] = item_hash;
  idx->inv_bits[pos * words + (slot_idx >> 6)] |= (1ULL << (slot_idx & 63));
  idx->inv_count++;
  return true;
}

static void inv_clear_bit(intersect_index_t *idx, uint64_t item_hash,
                          uint32_t slot_idx) {
  uint32_t words = idx->words;
  size_t mask = (size_t)idx->inv_cap - 1;
  size_t pos = (size_t)(item_hash & mask);
  while (!bits_empty(&idx->inv_bits[pos * words], words)) {
    if (idx->inv_hashes[pos] == item_hash) {
      idx->inv_bits[pos * words + (slot_idx >> 6)] &=
          ~(1ULL << (slot_idx & 63));
      if (!bits_empty(&idx->inv_bits[pos * words], words))
        return;
      /* backward-shift delete to keep probe chains clean */
      size_t hole = pos;
      for (size_t p = (pos + 1) & mask;
           !bits_empty(&idx->inv_bits[p * words], words); p = (p + 1) & mask) {
        size_t home = (size_t)(idx->inv_hashes[p] & mask);
        if (((p - home) & mask) >= ((p - hole) & mask)) {
          idx->inv_hashes[hole] = idx->inv_hashes[p];
          memcpy(&idx->inv_bits[hole * words], &idx->inv_bits[p * words],
                 words * sizeof(uint64_t));
          hole = p;
        }
      }
      idx->inv_hashes[hole] = 0;
      memset(&idx->inv_bits[hole * words], 0, words * sizeof(uint64_t));
      idx->inv_count--;
      return;
    }
    pos = (pos + 1) & mask;
  }
}

static bool slot_map_find(const intersect_index_t *idx, uint64_t hash,
                          const char *pattern, size_t len, uint32_t *out_slot) {
  size_t mask = (size_t)idx->map_cap - 1;
  size_t p = (size_t)(hash & mask);
  while (idx->slot_map[p].slot_idx) {
    if (idx->slot_map[p].hash == hash) {
      uint32_t s = idx->slot_map[p].slot_idx - 1;
      if (idx->slots[s].pattern_len == len &&
          memcmp(idx->str_pool + idx->slots[s].str_off, pattern, len) == 0) {
        *out_slot = s;
        return true;
      }
    }
    p = (p + 1) & mask;
  }
  return false;
}

static void slot_map_insert(intersect_index_t *idx, uint64_t hash,
                            uint32_t slot) {
  size_t mask = (size_t)idx->map_cap - 1;
  size_t p = (size_t)(hash & mask);
  while (idx->slot_map[p].slot_idx)
    p = (p + 1) & mask;
  idx->slot_map[p].hash = hash;
  idx->slot_map[p].slot_idx = slot + 1;
}

static void slot_map_remove(intersect_index_t *idx, uint64_t hash,
                            uint32_t slot) {
  size_t mask = (size_t)idx->map_cap - 1;
  size_t p = (size_t)(hash & mask);
  while (idx->slot_map[p].slot_idx) {
    if (idx->slot_map[p].hash == hash && idx->slot_map[p].slot_idx == slot + 1)
      break;
    p = (p + 1) & mask;
  }
  if (!idx->slot_map[p].slot_idx)
    return;
  size_t hole = p;
  for (size_t q = (p + 1) & mask; idx->slot_map[q].slot_idx;
       q = (q + 1) & mask) {
    size_t home = (size_t)(idx->slot_map[q].hash & mask);
    if (((q - home) & mask) >= ((q - hole) & mask)) {
      idx->slot_map[hole] = idx->slot_map[q];
      hole = q;
    }
  }
  idx->slot_map[hole].slot_idx = 0;
  idx->slot_map[hole].hash = 0;
}

static double slot_inherited_at(const intersect_slot_t *s, uint64_t now,
                                double half_life) {
  if (s->inherited_lower <= 0.0)
    return 0.0;
  return decay_since(s->inherited_lower, s->last_seen_ms, now, half_life);
}

static double slot_effective_lower(const intersect_slot_t *s,
                                   double live_store_lower, uint64_t now,
                                   double half_life) {
  double inh = slot_inherited_at(s, now, half_life);
  if (inh > 0.0) {
    double prev =
        s->last_store_lower > 0.0
            ? decay_since(s->last_store_lower, s->last_seen_ms, now, half_life)
            : 0.0;
    double tighten = live_store_lower - prev;
    if (tighten > 0.0) {
      inh -= tighten;
      if (inh < 0.0)
        inh = 0.0;
    }
  }
  return live_store_lower + inh;
}

uint16_t intersect_max_item_count(const intersect_index_t *idx) {
  return idx ? idx->max_item_count : 0;
}

static void evict_slot(intersect_index_t *idx, uint32_t s) {
  intersect_slot_t *slot = &idx->slots[s];
  if (!slot->occupied)
    return;
  const intersect_item_t *items = idx->items_pool + slot->items_off;
  for (uint16_t i = 0; i < slot->item_count; i++)
    inv_clear_bit(idx, items[i].hash, s);
  slot_map_remove(idx, slot->pattern_hash, s);
  slot->occupied = false;
  slot->last_store_lower = 0.0;
  slot->inherited_lower = 0.0;
  slot->genitor_covered = false;
  idx->count--;
  /* keep a high-water bound: callers use it only to skip impossible parent
   * searches. avoid an O(capacity) rescan on every largest-pattern eviction. */
}

static uint32_t pick_victim(const intersect_index_t *idx, const store_t *store,
                            uint64_t now, double half_life) {
  uint32_t victim = idx->capacity;
  double min_rate = 0.0;
  bool have_min = false;
  for (uint32_t i = 0; i < idx->capacity; i++) {
    const intersect_slot_t *s = &idx->slots[i];
    if (!s->occupied)
      continue;
    if (store && store->config && store->config->ops->query_text) {
      store_result_t qr = store->config->ops->query_text(
          store, idx->str_pool + s->str_off, now);
      if (!qr.count.present)
        return i;
    }
    double r =
        decay_since(s->last_store_lower, s->last_seen_ms, now, half_life);
    if (!have_min || r < min_rate) {
      have_min = true;
      min_rate = r;
      victim = i;
    }
  }
  return victim;
}

static bool ensure_pool_space(intersect_index_t *idx, const store_t *store,
                              bool is_items, size_t need, uint64_t now,
                              double half_life) {
  size_t *used = is_items ? &idx->items_used : &idx->str_used;
  size_t *cap = is_items ? &idx->items_cap : &idx->str_cap;
  size_t max_cap = is_items ? idx->items_max_cap : idx->str_max_cap;
  if (*used + need <= *cap)
    return true;
  pool_compact(idx, is_items);
  if (*used + need <= *cap &&
      (*used + need <= (*cap * 3U) / 4U || *cap >= max_cap))
    return true;
  if (pool_grow(idx, is_items, *used + need))
    return true;
  if (*used + need <= *cap)
    return true;
  /* evict weakest shadow slots until pattern fits within pool budget */
  while (idx->count > 0 && *used + need > *cap) {
    uint32_t v = pick_victim(idx, store, now, half_life);
    if (v >= idx->capacity)
      break;
    evict_slot(idx, v);
    pool_compact(idx, is_items);
  }
  return *used + need <= *cap;
}

void intersect_upsert(intersect_index_t *idx, const store_t *store,
                      const char *pattern, size_t pattern_len,
                      uint64_t pattern_hash, const uint64_t *item_hashes,
                      const uint16_t *item_offsets,
                      const uint16_t *item_lengths, uint16_t item_count,
                      double store_lower, double inherited_lower,
                      bool genitor_covered, uint64_t now, double half_life) {
  if (!idx || !pattern || !pattern_len ||
      pattern_len >= BISHFPM_MAX_PATTERN_LEN || !item_count ||
      item_count > BISHFPM_MAX_ITEMSET_ORDER)
    return;
  double sl = (isfinite(store_lower) && store_lower > 0.0) ? store_lower : 0.0;
  double inh = (isfinite(inherited_lower) && inherited_lower > 0.0)
                   ? inherited_lower
                   : 0.0;
  uint32_t existing;
  if (slot_map_find(idx, pattern_hash, pattern, pattern_len, &existing)) {
    idx->slots[existing].last_seen_ms = now;
    idx->slots[existing].last_store_lower = sl;
    idx->slots[existing].inherited_lower = inh;
    idx->slots[existing].genitor_covered = genitor_covered;
    return;
  }
  if (idx->count >= idx->capacity) {
    uint32_t victim = pick_victim(idx, store, now, half_life);
    if (victim < idx->capacity)
      evict_slot(idx, victim);
  }
  if (!ensure_pool_space(idx, store, false, pattern_len + 1, now, half_life) ||
      !ensure_pool_space(idx, store, true, item_count, now, half_life))
    return;

  uint32_t target = idx->capacity;
  for (uint32_t i = 0; i < idx->capacity; i++) {
    if (!idx->slots[i].occupied) {
      target = i;
      break;
    }
  }
  if (target >= idx->capacity)
    return;

  /* roll back partial bit postings if dynamic memory denies inverted growth */
  uint16_t posted = 0;
  for (; posted < item_count; posted++) {
    if (!inv_set_bit(idx, item_hashes[posted], target)) {
      for (uint16_t j = 0; j < posted; j++)
        inv_clear_bit(idx, item_hashes[j], target);
      return;
    }
  }

  intersect_slot_t *slot = &idx->slots[target];
  slot->pattern_hash = pattern_hash;
  slot->last_seen_ms = now;
  slot->last_store_lower = sl;
  slot->inherited_lower = inh;
  slot->genitor_covered = genitor_covered;
  slot->item_count = item_count;
  slot->pattern_len = (uint16_t)pattern_len;
  slot->str_off = (uint32_t)idx->str_used;
  memcpy(idx->str_pool + idx->str_used, pattern, pattern_len);
  idx->str_pool[idx->str_used + pattern_len] = '\0';
  idx->str_used += pattern_len + 1;

  slot->items_off = (uint32_t)idx->items_used;
  intersect_item_t *dst_items = idx->items_pool + idx->items_used;
  for (uint16_t i = 0; i < item_count; i++) {
    dst_items[i].hash = item_hashes[i];
    dst_items[i].offset = item_offsets[i];
    dst_items[i].length = item_lengths[i];
  }
  idx->items_used += item_count;

  slot->occupied = true;
  slot_map_insert(idx, pattern_hash, target);
  idx->count++;
  if (item_count > idx->max_item_count)
    idx->max_item_count = item_count;
}

void intersect_lookup_genitor(const intersect_index_t *idx, const char *pattern,
                              size_t pattern_len, uint64_t pattern_hash,
                              uint64_t now, double half_life,
                              intersect_genitor_state_t *out) {
  *out = (intersect_genitor_state_t){0};
  if (!idx || !pattern || !pattern_len)
    return;
  uint32_t slot;
  if (!slot_map_find(idx, pattern_hash, pattern, pattern_len, &slot))
    return;
  const intersect_slot_t *s = &idx->slots[slot];
  out->inherited_lower = slot_inherited_at(s, now, half_life);
  out->store_lower =
      s->last_store_lower > 0.0
          ? decay_since(s->last_store_lower, s->last_seen_ms, now, half_life)
          : 0.0;
  out->genitor_covered = s->genitor_covered;
  out->found = true;
}

double intersect_lookup_effective(const intersect_index_t *idx,
                                  const char *pattern, size_t pattern_len,
                                  uint64_t pattern_hash,
                                  double live_store_lower, uint64_t now,
                                  double half_life) {
  if (!idx || !pattern || !pattern_len)
    return live_store_lower;
  uint32_t slot;
  if (!slot_map_find(idx, pattern_hash, pattern, pattern_len, &slot))
    return live_store_lower;
  return slot_effective_lower(&idx->slots[slot], live_store_lower, now,
                              half_life);
}

typedef struct {
  uint32_t slot;
  uint16_t overlap;
  double rate;
} intersect_hit_t;

static int compare_hits(const void *a, const void *b) {
  const intersect_hit_t *x = a, *y = b;
  if (x->overlap != y->overlap)
    return (x->overlap < y->overlap) - (x->overlap > y->overlap);
  if (x->rate != y->rate)
    return (x->rate < y->rate) - (x->rate > y->rate);
  return (x->slot > y->slot) - (x->slot < y->slot);
}

static int compare_sized(const char *a, size_t alen, const char *b,
                         size_t blen) {
  size_t min_len = alen < blen ? alen : blen;
  int cmp = memcmp(a, b, min_len);
  if (cmp)
    return cmp;
  return (alen > blen) - (alen < blen);
}

static uint16_t exact_overlap_count(const char *const *e_items,
                                    const size_t *e_lengths, uint16_t e_count,
                                    const char *spat,
                                    const intersect_item_t *sitems,
                                    uint16_t s_count) {
  uint16_t ei = 0, si = 0, k = 0;
  while (ei < e_count && si < s_count) {
    int cmp = compare_sized(e_items[ei], e_lengths[ei],
                            spat + sitems[si].offset, sitems[si].length);
    if (cmp < 0) {
      ei++;
    } else if (cmp > 0) {
      si++;
    } else {
      k++;
      ei++;
      si++;
    }
  }
  return k;
}

size_t intersect_collect(const intersect_index_t *idx, const store_t *store,
                         const char *const *e_items, const size_t *e_lengths,
                         const uint64_t *e_hashes, uint16_t e_count,
                         uint32_t min_order, uint32_t max_out,
                         bool collect_genitor, bool collect_root_genitor,
                         uint64_t now, double half_life,
                         wide_candidate_t *candidates, uint32_t *stale_out,
                         size_t *stale_count) {
  if (stale_count)
    *stale_count = 0;
  if (!idx || !idx->count || !max_out || e_count < min_order)
    return 0;
  if (e_count == min_order &&
      (!collect_root_genitor || idx->max_item_count <= e_count))
    return 0;
  uint16_t overlap[INTERSECT_MAX_CAP];
  memset(overlap, 0, idx->capacity * sizeof(uint16_t));

  uint32_t words = idx->words;
  size_t mask = (size_t)idx->inv_cap - 1;
  for (uint16_t i = 0; i < e_count; i++) {
    uint64_t h = e_hashes[i];
    size_t pos = (size_t)(h & mask);
    while (!bits_empty(&idx->inv_bits[pos * words], words)) {
      if (idx->inv_hashes[pos] == h) {
        const uint64_t *bits = &idx->inv_bits[pos * words];
        for (uint32_t w = 0; w < words; w++) {
          uint64_t v = bits[w];
          while (v) {
            unsigned bit = ctz64(v);
            uint32_t s = (w << 6) + bit;
            if (s < idx->capacity)
              overlap[s]++;
            v &= v - 1;
          }
        }
        break;
      }
      pos = (pos + 1) & mask;
    }
  }

  intersect_hit_t hits[INTERSECT_MAX_CAP];
  size_t hit_count = 0;
  for (uint32_t s = 0; s < idx->capacity; s++) {
    if (!idx->slots[s].occupied || overlap[s] < min_order)
      continue;
    const intersect_slot_t *slot = &idx->slots[s];
    uint16_t ov = overlap[s];
    bool root_superset = false;
    if (ov >= e_count) {
      /* repeated roots are common. a byte-identical key can produce
       * neither a proper intersection nor a strict parent. */
      if (slot->pattern_hash == candidates[0].hash &&
          slot->pattern_len == candidates[0].pattern_len &&
          memcmp(idx->str_pool + slot->str_off, candidates[0].pattern,
                 slot->pattern_len) == 0)
        continue;
      /* check strict superset R > E (and recover exact overlap if a hash
       * collision inflated ov above e_count) */
      uint16_t exact_k = exact_overlap_count(
          e_items, e_lengths, e_count, idx->str_pool + slot->str_off,
          idx->items_pool + slot->items_off, slot->item_count);
      if (exact_k == e_count && slot->item_count > e_count) {
        if (!collect_root_genitor)
          continue;
        root_superset = true;
      } else if (exact_k >= min_order && exact_k < e_count) {
        ov = exact_k;
      } else {
        continue;
      }
    }
    if (!root_superset && e_count <= min_order)
      continue;
    double rate;
    if (store) {
      store_result_t q = store->config->ops->query_text(
          store, idx->str_pool + slot->str_off, now);
      if (!q.count.present) {
        /* parent-only probes must not change which index slots are freed.
         * slot order breaks ties when later intersections compete for space. */
        if (!root_superset && stale_out && stale_count &&
            *stale_count < INTERSECT_MAX_CAP)
          stale_out[(*stale_count)++] = s;
        continue;
      }
      rate = q.count.lower;
    } else {
      rate = decay_since(slot->last_store_lower, slot->last_seen_ms, now,
                         half_life);
    }
    if (root_superset) {
      double parent_rate = slot_effective_lower(slot, rate, now, half_life);
      if (parent_rate > candidates[0].genitor_lower) {
        candidates[0].genitor_lower = parent_rate;
        candidates[0].genitor_hash = slot->pattern_hash;
        candidates[0].genitor_slot = s;
      }
      continue;
    }
    hits[hit_count].slot = s;
    hits[hit_count].overlap = ov;
    hits[hit_count].rate = rate;
    hit_count++;
  }
  if (!hit_count)
    return 0;
  if (hit_count > 1)
    qsort(hits, hit_count, sizeof(intersect_hit_t), compare_hits);

  size_t produced = 0;
  uint16_t min_selected_order = UINT16_MAX;
  char scratch_pat[BISHFPM_MAX_PATTERN_LEN];
  for (size_t hi = 0; hi < hit_count; hi++) {
    bool full = produced >= max_out;
    /* hits are sorted by descending overlap. once even that upper bound
     * is too small, no remaining hit can match a selected candidate. */
    if (full && (!collect_genitor || hits[hi].overlap < min_selected_order))
      break;
    const intersect_slot_t *slot = &idx->slots[hits[hi].slot];
    /* once max_out is reached, only strict supersets can improve genitor
     * support on already-selected candidates */
    if (full && slot->item_count <= min_selected_order)
      continue;
    const char *spat = idx->str_pool + slot->str_off;
    const intersect_item_t *sitems = idx->items_pool + slot->items_off;
    char *pat_dst = full ? scratch_pat : candidates[1 + produced].pattern;
    uint16_t *idx_dst = full ? NULL : candidates[1 + produced].item_indices;
    uint16_t k = 0;
    size_t plen = 0;
    uint16_t ei = 0, si = 0;
    while (ei < e_count && si < slot->item_count) {
      const char *sitem = spat + sitems[si].offset;
      size_t slen = sitems[si].length;
      int cmp = compare_sized(e_items[ei], e_lengths[ei], sitem, slen);
      if (cmp < 0) {
        ei++;
      } else if (cmp > 0) {
        si++;
      } else {
        size_t need = (k ? 1U : 0U) + e_lengths[ei];
        if (plen + need >= BISHFPM_MAX_PATTERN_LEN) {
          k = 0;
          break;
        }
        if (k)
          pat_dst[plen++] = BISHFPM_ITEM_DELIM;
        memcpy(pat_dst + plen, e_items[ei], e_lengths[ei]);
        plen += e_lengths[ei];
        if (idx_dst)
          idx_dst[k] = ei;
        k++;
        ei++;
        si++;
      }
    }
    if (k < min_order || k >= e_count)
      continue;
    pat_dst[plen] = '\0';
    double genitor =
        (collect_genitor && k < slot->item_count)
            ? slot_effective_lower(slot, hits[hi].rate, now, half_life)
            : 0.0;
    if (full && genitor <= 0.0)
      continue;
    uint64_t hash = bishfpm_murmur3_64(pat_dst, plen, idx->hash_seed);

    /* deduplicate against E (slot 0) and earlier intersections in this event,
     * preserving the highest strict-superset support */
    bool dup = false;
    for (size_t prev = 0; prev <= produced; prev++) {
      if (candidates[prev].hash == hash &&
          candidates[prev].pattern_len == (uint16_t)plen &&
          memcmp(candidates[prev].pattern, pat_dst, plen) == 0) {
        if (genitor > candidates[prev].genitor_lower) {
          candidates[prev].genitor_lower = genitor;
          candidates[prev].genitor_hash = slot->pattern_hash;
          candidates[prev].genitor_slot = hits[hi].slot;
        }
        dup = true;
        break;
      }
    }
    if (dup || full)
      continue;
    wide_candidate_t *out = &candidates[1 + produced];
    out->pattern_len = (uint16_t)plen;
    out->item_count = k;
    out->hash = hash;
    out->genitor_lower = genitor;
    out->genitor_hash = genitor > 0.0 ? slot->pattern_hash : 0;
    out->genitor_slot = genitor > 0.0 ? hits[hi].slot : 0;
    if (k < min_selected_order)
      min_selected_order = k;
    produced++;
  }
  return produced;
}

void intersect_evict_slots(intersect_index_t *idx, const uint32_t *slots,
                           size_t count) {
  if (!idx || !slots || !count)
    return;
  for (size_t i = 0; i < count; i++) {
    if (slots[i] < idx->capacity && idx->slots[slots[i]].occupied)
      evict_slot(idx, slots[i]);
  }
}

double intersect_slot_live_effective(const intersect_index_t *idx,
                                     const store_t *store, uint32_t slot,
                                     uint64_t hash, uint64_t now,
                                     double half_life) {
  if (!idx || !store || !store->config || !store->config->ops->query_text ||
      slot >= idx->capacity)
    return 0.0;
  const intersect_slot_t *s = &idx->slots[slot];
  if (!s->occupied || s->pattern_hash != hash)
    return 0.0;
  store_result_t qr =
      store->config->ops->query_text(store, idx->str_pool + s->str_off, now);
  if (!qr.count.present)
    return 0.0;
  return slot_effective_lower(s, qr.count.lower, now, half_life);
}

void intersect_prune(intersect_index_t *idx, const store_t *store,
                     uint64_t now) {
  if (!idx || !store || !store->config || !store->config->ops->query_text)
    return;
  bool evicted = false;
  for (uint32_t s = 0; s < idx->capacity; s++) {
    if (!idx->slots[s].occupied)
      continue;
    store_result_t qr = store->config->ops->query_text(
        store, idx->str_pool + idx->slots[s].str_off, now);
    if (!qr.count.present) {
      evict_slot(idx, s);
      evicted = true;
    }
  }
  if (evicted) {
    pool_compact(idx, false);
    pool_compact(idx, true);
  }
}
