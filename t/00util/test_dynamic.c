#include "bishfpm.h"
#include "bishfpm_hash.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Independent allocator accounting: no library-private layouts or ledger reads.
 */
typedef struct {
  void *p;
  size_t bytes;
} allocation_t;
static allocation_t allocations[65536];
static size_t live_bytes, peak_bytes, fail_after = SIZE_MAX;
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
char *__real_strdup(const char *);
void __real_free(void *);
static int fail(void) {
  if (fail_after == SIZE_MAX)
    return 0;
  if (!fail_after)
    return 1;
  fail_after--;
  return 0;
}
static void *record(void *p, size_t bytes) {
  if (!p)
    return NULL;
  for (size_t i = 0; i < 65536; i++) {
    if (!allocations[i].p) {
      allocations[i] = (allocation_t){p, bytes};
      live_bytes += bytes;
      if (live_bytes > peak_bytes)
        peak_bytes = live_bytes;
      return p;
    }
  }
  abort();
}
void *__wrap_malloc(size_t n) {
  return fail() ? NULL : record(__real_malloc(n), n);
}
void *__wrap_calloc(size_t n, size_t size) {
  return fail() ? NULL : record(__real_calloc(n, size), n * size);
}
char *__wrap_strdup(const char *s) {
  return fail() ? NULL : record(__real_strdup(s), strlen(s) + 1);
}
void __wrap_free(void *p) {
  if (!p)
    return;
  for (size_t i = 0; i < 65536; i++) {
    if (allocations[i].p == p) {
      live_bytes -= allocations[i].bytes;
      allocations[i].p = NULL;
      __real_free(p);
      return;
    }
  }
  abort();
}
static void audit(bishfpm_t *e) {
  bishfpm_memory_stats_t m;
  bishfpm_stats_t s;
  bishfpm_get_memory_stats(e, &m);
  bishfpm_get_stats(e, &s);
  assert(m.current_bytes == live_bytes && s.memory_current_bytes == live_bytes);
  assert(m.peak_bytes == peak_bytes && m.peak_bytes <= m.limit_bytes);
  assert(m.current_bytes <= m.peak_bytes &&
         s.memory_bound_bytes == m.limit_bytes);
}
static void clean(void) {
  assert(live_bytes == 0);
  peak_bytes = 0;
}
static bishfpm_config_t config(void) {
  bishfpm_config_t c;
  bishfpm_config_default(&c);
  c.max_groups = 1000;
  c.topk_k = 1;
  c.item_rate_threshold = c.item_share_threshold = c.promotion_fraction =
      c.min_pattern_rate = 0;
  c.surge_mode = BISHFPM_SURGE_NONE;
  c.intersection_capacity = 0;
  c.subsumption_ratio = 0;
  c.closure_ratio = 0;
  return c;
}
static bishfpm_options_t dynamic(unsigned fss) {
  bishfpm_options_t o = {fss ? BISHFPM_STORE_FSS : BISHFPM_STORE_SS,
                         fss ? 17U : 0U, BISHFPM_MEMORY_DYNAMIC};
  return o;
}
static void growth_and_denial(void) {
  bishfpm_config_t c = config();
  c.max_memory_bytes = 384U << 10;
  c.max_facets_per_group = 16;
  c.facet_capacity = 16;
  c.min_itemset_order = c.max_itemset_order = 1;
  assert(!bishfpm_create(&c));
  bishfpm_options_t o = dynamic(0);
  bishfpm_t *e = bishfpm_create_with_options(&c, &o);
  assert(e);
  audit(e);
  size_t baseline = live_bytes;
  char names[64][24];
  const char *keys[64];
  for (unsigned i = 0; i < 64; i++) {
    snprintf(names[i], sizeof(names[i]), "f%02u=val%02u", i % 15, i);
    keys[i] = names[i];
  }
  /* add distinct single-item events until cooldown growth hits dynamic cap */
  int emitted = 0;
  for (unsigned i = 0; i < 16; i++) {
    int rc = bishfpm_add_event(e, "g", 1000, keys + i, 1, NULL, NULL);
    assert(rc >= 0);
    emitted += rc;
    audit(e);
  }
  assert(emitted > 0);
  bishfpm_vocabulary_stats_t v;
  assert(bishfpm_get_vocabulary_stats(e, "g", &v));
  assert(v.retained_items == 16 && v.item_limit == 256 &&
         v.remaining_items == 240);
  /* fill remaining budget with new groups until allocation is denied */
  int rejected = 0;
  char gname[32];
  for (unsigned gi = 0; gi < 64 && !rejected; gi++) {
    snprintf(gname, sizeof(gname), "grp%02u", gi);
    int rc = bishfpm_add_event(e, gname, 1000, keys, 1, NULL, NULL);
    if (rc < 0)
      rejected = 1;
  }
  assert(rejected);
  bishfpm_memory_stats_t memory;
  bishfpm_get_memory_stats(e, &memory);
  assert(memory.allocation_denials && memory.event_rejections >= 1);
  bishfpm_rejection_stats_t r;
  bishfpm_get_rejection_stats(e, &r);
  assert(r.allocation_failure >= 1);
  audit(e);
  /* an expired cooldown rebuild adds a spare; audit the transient overlap */
  assert(bishfpm_prune(e, 11000, .001) == 0);
  audit(e);
  /* no allocation is required to retire groups, even with no spare budget */
  fail_after = 0;
  assert(bishfpm_prune(e, 11000, 100) >= 1);
  fail_after = SIZE_MAX;
  audit(e);
  assert(live_bytes == baseline);
  assert(!bishfpm_get_vocabulary_stats(e, "g", &v));
  bishfpm_free(e);
  clean();
}
static void group_tables_and_pruning(unsigned fss) {
  bishfpm_config_t c = config();
  c.max_memory_bytes = 32U << 20;
  c.max_facets_per_group = 4;
  c.facet_capacity = 4;
  bishfpm_options_t o = dynamic(fss);
  bishfpm_t *e = bishfpm_create_with_options(&c, &o);
  assert(e);
  const char *key[] = {"a"};
  char groups[100][32];
  unsigned nonce = 0;
  for (unsigned i = 0; i < 100; i++) {
    do {
      snprintf(groups[i], sizeof(groups[i]), "group%u", nonce++);
    } while ((bishfpm_hash_str(groups[i], c.hash_seed) & 255) != 255);
    assert(bishfpm_add_event(e, groups[i], 1000, key, 1, NULL, NULL) == 0);
    audit(e);
  }
  /* Keep half the groups, exercise a group-table rebuild and marginal pruning.
   */
  for (unsigned i = 0; i < 100; i += 2) {
    assert(bishfpm_add_event_weighted(e, groups[i], 1000, key, 1, 10, NULL,
                                      NULL) == 0);
  }
  fail_after = 0;
  assert(bishfpm_prune(e, 1000, 2) == 50);
  fail_after = SIZE_MAX;
  audit(e);
  for (unsigned i = 0; i < 100; i++)
    assert(bishfpm_group_rate(e, groups[i], 1000) == (i % 2 ? 0 : 11));
  assert(bishfpm_prune(e, 1000, 12) == 50);
  audit(e);
  bishfpm_free(e);
  clean();
}
static void marginal_prune_without_allocation(void) {
  bishfpm_config_t c = config();
  c.max_memory_bytes = 512U << 10;
  c.min_pattern_rate = 1e100;
  bishfpm_options_t o = dynamic(0);
  bishfpm_t *e = bishfpm_create_with_options(&c, &o);
  assert(e);
  char names[32][16];
  const char *keys[32];
  unsigned nonce = 0;
  for (unsigned i = 0; i < 32; i++) {
    do {
      snprintf(names[i], sizeof(names[i]), "key%u", nonce++);
    } while ((bishfpm_hash_str(names[i], c.hash_seed) & 63) != 63);
    keys[i] = names[i];
    assert(bishfpm_add_event_weighted(e, "g", 1000, keys + i, 1, i % 2 ? 1 : 10,
                                      NULL, NULL) == 0);
  }
  fail_after = 0;
  assert(bishfpm_prune(e, 1000, 2) == 0);
  fail_after = SIZE_MAX;
  audit(e);
  bishfpm_vocabulary_stats_t v;
  assert(bishfpm_get_vocabulary_stats(e, "g", &v) && v.retained_items == 16);
  for (unsigned i = 0; i < 32; i++)
    assert(bishfpm_item_rate(e, "g", keys[i], 1000) == (i % 2 ? 0 : 10));
  assert(bishfpm_add_event(e, "g", 1001, keys + 1, 1, NULL, NULL) == 0);
  audit(e);
  bishfpm_free(e);
  clean();
}

static void injected_failures(void) {
  for (unsigned fss = 0; fss < 2; fss++) {
    bishfpm_config_t c = config();
    c.max_memory_bytes = 4U << 20;
    c.topk_k = 8;
    c.max_facets_per_group = 4;
    c.facet_capacity = 32;
    c.min_itemset_order = 2;
    c.max_itemset_order = 32;
    c.min_pattern_rate = 1e100;
    bishfpm_options_t o = dynamic(fss);
    unsigned success = 0;
    for (unsigned site = 0; site < 32; site++) {
      fail_after = site;
      bishfpm_t *e = bishfpm_create_with_options(&c, &o);
      fail_after = SIZE_MAX;
      if (e) {
        audit(e);
        bishfpm_free(e);
        success++;
      }
      clean();
      if (success)
        break;
    }
    assert(success);
    char names[34][16];
    const char *keys[34];
    for (unsigned i = 0; i < 34; i++) {
      snprintf(names[i], sizeof(names[i]), "key%03u", i);
      keys[i] = names[i];
    }
    for (unsigned seeded = 0; seeded < 2; seeded++) {
      success = 0;
      for (unsigned site = 0; site < 32; site++) {
        bishfpm_t *e = bishfpm_create_with_options(&c, &o);
        assert(e);
        if (seeded)
          assert(bishfpm_add_event(e, "g", 1000, keys, 2, NULL, NULL) == 0);
        audit(e);
        bishfpm_count_bounds_t old_bounds;
        assert(bishfpm_pattern_bounds(e, "g", "key000\037key001", 1000,
                                      &old_bounds));
        fail_after = site;
        int result =
            bishfpm_add_event(e, "g", 100000, keys + 32, 2, NULL, NULL);
        fail_after = SIZE_MAX;
        if (result < 0) {
          bishfpm_count_bounds_t bounds;
          assert(bishfpm_pattern_bounds(e, "g", "key000\037key001", 1000,
                                        &bounds));
          assert(bounds.lower == old_bounds.lower &&
                 bounds.upper == old_bounds.upper &&
                 bounds.resident == old_bounds.resident &&
                 bounds.known == old_bounds.known);
          assert(bishfpm_group_rate(e, "g", 1000) == seeded);
          assert(bishfpm_item_rate(e, "g", keys[32], 1000) == 0);
          bishfpm_memory_stats_t m;
          bishfpm_get_memory_stats(e, &m);
          assert(m.event_rejections == 0); /* OS failure, not budget denial. */
          assert(bishfpm_add_event(e, "g", 1001, keys + 32, 2, NULL, NULL) ==
                 0);
        } else {
          success++;
        }
        audit(e);
        bishfpm_free(e);
        clean();
        if (success)
          break;
      }
      assert(success);
    }
  }
}
/* topk str_pool growth denial must reject before committing the event */
static void pattern_pool_growth_denial(void) {
  bishfpm_config_t c = config();
  c.max_groups = 1;
  c.max_event_items = 4;
  c.max_facets_per_group = 1;
  c.facet_capacity = 4;
  c.facet_delimiter = '\0';
  c.topk_k = 1;
  c.min_itemset_order = 1;
  c.max_itemset_order = 4;
  c.min_pattern_rate = 1e100;
  c.max_memory_bytes = 1U << 20;
  bishfpm_options_t o = dynamic(0);
  /* first measure exact footprint after creating group "g" with a 200-byte
   * resident pattern that fits in initial 256-byte str_pool */
  char res_a[100], res_b[100];
  memset(res_a, 'a', sizeof(res_a) - 1);
  res_a[sizeof(res_a) - 1] = '\0';
  memset(res_b, 'b', sizeof(res_b) - 1);
  res_b[sizeof(res_b) - 1] = '\0';
  const char *resident[] = {res_a, res_b};
  bishfpm_t *probe = bishfpm_create_with_options(&c, &o);
  assert(probe);
  assert(bishfpm_add_event(probe, "g", 1000, resident, 2, NULL, NULL) == 0);
  bishfpm_memory_stats_t pm;
  bishfpm_get_memory_stats(probe, &pm);
  size_t base_bytes = pm.current_bytes;
  bishfpm_free(probe);
  clean();

  /* cap memory just 256 bytes above base so 512-byte str_pool growth is denied
   */
  c.max_memory_bytes = base_bytes + 256;
  bishfpm_t *e = bishfpm_create_with_options(&c, &o);
  assert(e);
  assert(bishfpm_add_event(e, "g", 1000, resident, 2, NULL, NULL) == 0);
  audit(e);

  /* repeating the already-resident 200-byte pattern needs 0 new pool bytes */
  assert(bishfpm_add_event(e, "g", 1000, resident, 2, NULL, NULL) == 0);
  assert(bishfpm_group_rate(e, "g", 1000) == 2.0);
  audit(e);

  /* replacing heap[0] with a 150-byte pattern fits in 256 bytes via in-place
   * compaction without growing str_pool */
  char rep_a[75], rep_b[75];
  memset(rep_a, 'm', sizeof(rep_a) - 1);
  rep_a[sizeof(rep_a) - 1] = '\0';
  memset(rep_b, 'n', sizeof(rep_b) - 1);
  rep_b[sizeof(rep_b) - 1] = '\0';
  const char *replace_fit[] = {rep_a, rep_b};
  assert(bishfpm_add_event(e, "g", 1000, replace_fit, 2, NULL, NULL) == 0);
  assert(bishfpm_group_rate(e, "g", 1000) == 3.0);
  audit(e);

  char wide_a[160], wide_b[160];
  memset(wide_a, 'x', sizeof(wide_a) - 1);
  wide_a[sizeof(wide_a) - 1] = '\0';
  memset(wide_b, 'y', sizeof(wide_b) - 1);
  wide_b[sizeof(wide_b) - 1] = '\0';
  const char *big[] = {wide_a, wide_b};
  assert(bishfpm_add_event(e, "g", 1000, big, 2, NULL, NULL) == -1);
  assert(bishfpm_group_rate(e, "g", 1000) == 3.0);
  assert(bishfpm_item_rate(e, "g", wide_a, 1000) == 0.0);
  bishfpm_rejection_stats_t rej;
  bishfpm_get_rejection_stats(e, &rej);
  assert(rej.allocation_failure == 1);
  bishfpm_pattern_pressure_t press;
  assert(bishfpm_get_pattern_pressure(e, "g", &press));
  assert(press.rejected_updates == 0);
  audit(e);
  bishfpm_free(e);
  clean();

  /* FSS filtered miss must not trigger str_pool growth at the memory cap */
  c.max_memory_bytes = 1U << 20;
  o = dynamic(1);
  probe = bishfpm_create_with_options(&c, &o);
  assert(probe);
  assert(bishfpm_add_event_weighted(probe, "g", 1000, resident, 2, 50, NULL,
                                    NULL) == 0);
  bishfpm_get_memory_stats(probe, &pm);
  base_bytes = pm.current_bytes;
  bishfpm_free(probe);
  clean();

  c.max_memory_bytes = base_bytes + 256;
  e = bishfpm_create_with_options(&c, &o);
  assert(e);
  assert(bishfpm_add_event_weighted(e, "g", 1000, resident, 2, 50, NULL,
                                    NULL) == 0);
  /* weight 1 < 50 is filtered by FSS sketch, so 320-byte pattern needs 0 pool
   * bytes and succeeds without denial */
  assert(bishfpm_add_event(e, "g", 1000, big, 2, NULL, NULL) == 0);
  assert(bishfpm_get_pattern_pressure(e, "g", &press));
  assert(press.filtered_updates == 1 && press.rejected_updates == 0);
  audit(e);
  bishfpm_free(e);
  clean();

  /* P1: intra-event eviction turns a resident intersection into a new
   * admission that must be reserved before commit */
  {
    bishfpm_config_t ic = config();
    ic.max_groups = 1;
    ic.max_event_items = 4;
    ic.max_facets_per_group = 1;
    ic.facet_capacity = 8;
    ic.facet_delimiter = '\0';
    ic.topk_k = 2;
    ic.min_itemset_order = 2;
    ic.max_itemset_order = 4;
    ic.intersection_capacity = 8;
    ic.max_intersections_per_event = 4;
    ic.min_pattern_rate = 1e100;
    ic.max_memory_bytes = 1U << 20;
    bishfpm_options_t io = dynamic(0);

    char a90[92], b90[92];
    memset(a90, 'a', sizeof(a90) - 1);
    a90[sizeof(a90) - 1] = '\0';
    memset(b90, 'b', sizeof(b90) - 1);
    b90[sizeof(b90) - 1] = '\0';
    const char *ab90[] = {a90, b90};
    const char *xy[] = {"x", "y"};
    const char *abc90[] = {a90, b90, "c_extra"};

    probe = bishfpm_create_with_options(&ic, &io);
    assert(probe);
    assert(bishfpm_add_event(probe, "g", 1000, ab90, 2, NULL, NULL) == 0);
    assert(bishfpm_add_event_weighted(probe, "g", 1000, xy, 2, 2, NULL, NULL) ==
           0);
    bishfpm_get_memory_stats(probe, &pm);
    base_bytes = pm.current_bytes;
    bishfpm_free(probe);
    clean();

    /* str_pool is 256 bytes (live ~190); abc90 evicts ab90, then intersection
     * ab90 evicts xy needing ~380 bytes -> must reject before commit */
    ic.max_memory_bytes = base_bytes + 256;
    e = bishfpm_create_with_options(&ic, &io);
    assert(e);
    assert(bishfpm_add_event(e, "g", 1000, ab90, 2, NULL, NULL) == 0);
    assert(bishfpm_add_event_weighted(e, "g", 1000, xy, 2, 2, NULL, NULL) == 0);
    assert(bishfpm_add_event_weighted(e, "g", 1000, abc90, 3, 2, NULL, NULL) ==
           -1);
    assert(bishfpm_group_rate(e, "g", 1000) == 3.0);
    assert(bishfpm_item_rate(e, "g", "c_extra", 1000) == 0.0);
    assert(bishfpm_get_pattern_pressure(e, "g", &press));
    assert(press.rejected_updates == 0);
    audit(e);
    bishfpm_free(e);
    clean();
  }

  /* P2: two non-resident replacements in one event credit both evicted slots
   * and fit in-place at the 256-byte pool cap */
  {
    bishfpm_config_t mc = config();
    mc.max_groups = 1;
    mc.max_event_items = 4;
    mc.max_facets_per_group = 1;
    mc.facet_capacity = 8;
    mc.facet_delimiter = '\0';
    mc.topk_k = 2;
    mc.min_itemset_order = 2;
    mc.max_itemset_order = 4;
    mc.intersection_capacity = 8;
    mc.max_intersections_per_event = 4;
    mc.min_pattern_rate = 1e100;
    mc.max_memory_bytes = 1U << 20;
    bishfpm_options_t mo = dynamic(0);

    char a45[46], b45[46], c45[46], d45[46];
    memset(a45, 'a', sizeof(a45) - 1);
    a45[sizeof(a45) - 1] = '\0';
    memset(b45, 'b', sizeof(b45) - 1);
    b45[sizeof(b45) - 1] = '\0';
    memset(c45, 'c', sizeof(c45) - 1);
    c45[sizeof(c45) - 1] = '\0';
    memset(d45, 'd', sizeof(d45) - 1);
    d45[sizeof(d45) - 1] = '\0';
    const char *p0[] = {a45, b45, "x"};
    const char *p1[] = {c45, d45};
    const char *ev[] = {a45, b45, "y"};

    probe = bishfpm_create_with_options(&mc, &mo);
    assert(probe);
    assert(bishfpm_add_event(probe, "g", 1000, p0, 3, NULL, NULL) == 0);
    assert(bishfpm_add_event(probe, "g", 1000, p1, 2, NULL, NULL) == 0);
    bishfpm_get_memory_stats(probe, &pm);
    base_bytes = pm.current_bytes;
    bishfpm_free(probe);
    clean();

    mc.max_memory_bytes = base_bytes + 256;
    e = bishfpm_create_with_options(&mc, &mo);
    assert(e);
    assert(bishfpm_add_event(e, "g", 1000, p0, 3, NULL, NULL) == 0);
    assert(bishfpm_add_event(e, "g", 1000, p1, 2, NULL, NULL) == 0);
    assert(bishfpm_add_event_weighted(e, "g", 1000, ev, 3, 2, NULL, NULL) == 0);
    assert(bishfpm_group_rate(e, "g", 1000) == 4.0);
    assert(bishfpm_get_pattern_pressure(e, "g", &press));
    assert(press.rejected_updates == 0);
    audit(e);
    bishfpm_free(e);
    clean();
  }

  /* P1: tie-breaking matches real heap[0] eviction order when a longer
   * non-candidate at heap[0] ties with a shorter resident candidate at heap[1]
   */
  {
    bishfpm_config_t tc = config();
    tc.max_groups = 1;
    tc.max_event_items = 4;
    tc.max_facets_per_group = 1;
    tc.facet_capacity = 8;
    tc.facet_delimiter = '\0';
    tc.topk_k = 2;
    tc.min_itemset_order = 2;
    tc.max_itemset_order = 4;
    tc.intersection_capacity = 8;
    tc.max_intersections_per_event = 4;
    tc.min_pattern_rate = 1e100;
    tc.max_memory_bytes = 1U << 20;
    bishfpm_options_t to = dynamic(0);

    char x100[101], y100[101], c80[81];
    memset(x100, 'x', sizeof(x100) - 1);
    x100[sizeof(x100) - 1] = '\0';
    memset(y100, 'y', sizeof(y100) - 1);
    y100[sizeof(y100) - 1] = '\0';
    memset(c80, 'c', sizeof(c80) - 1);
    c80[sizeof(c80) - 1] = '\0';
    const char *xy200[] = {x100, y100};
    const char *ab20[] = {"a_short000", "b_short000"};
    const char *abc100[] = {"a_short000", "b_short000", c80};

    probe = bishfpm_create_with_options(&tc, &to);
    assert(probe);
    assert(bishfpm_add_event(probe, "g", 1000, xy200, 2, NULL, NULL) == 0);
    assert(bishfpm_add_event(probe, "g", 1000, ab20, 2, NULL, NULL) == 0);
    bishfpm_get_memory_stats(probe, &pm);
    base_bytes = pm.current_bytes;
    bishfpm_free(probe);
    clean();

    /* heap[0]=xy200 (len ~201, rate 1), heap[1]=ab20 (len ~21, rate 1); real
     * heap evicts heap[0], fitting abc100 + ab20 in 126 <= 256 bytes */
    tc.max_memory_bytes = base_bytes + 256;
    e = bishfpm_create_with_options(&tc, &to);
    assert(e);
    assert(bishfpm_add_event(e, "g", 1000, xy200, 2, NULL, NULL) == 0);
    assert(bishfpm_add_event(e, "g", 1000, ab20, 2, NULL, NULL) == 0);
    assert(bishfpm_add_event_weighted(e, "g", 1000, abc100, 3, 2, NULL, NULL) ==
           0);
    assert(bishfpm_group_rate(e, "g", 1000) == 4.0);
    bishfpm_count_bounds_t tb;
    assert(
        bishfpm_pattern_bounds(e, "g", "a_short000\037b_short000", 1000, &tb) &&
        tb.resident);
    assert(bishfpm_get_pattern_pressure(e, "g", &press));
    assert(press.rejected_updates == 0);
    audit(e);
    bishfpm_free(e);
    clean();
  }

  /* P1/P2: n > 512 in-place compaction preserves heap[] order via slot_map
   * scratch, and all-resident multi-candidate batches never grow str_pool */
  {
    bishfpm_config_t lc = config();
    lc.max_groups = 1;
    lc.max_event_items = 4;
    lc.max_facets_per_group = 1;
    lc.facet_capacity = 1024;
    lc.facet_delimiter = '\0';
    lc.topk_k = 520;
    lc.min_itemset_order = 2;
    lc.max_itemset_order = 4;
    lc.intersection_capacity = 8;
    lc.max_intersections_per_event = 4;
    lc.min_pattern_rate = 1e100;
    lc.max_memory_bytes = 2U << 20;
    bishfpm_options_t lo = dynamic(0);

    /* run an uncompacted reference engine first using a short 10-byte pad
     * (1120 * 22 B = 24.6 KiB << 66.5 KiB str_cap, so str_pool never compacts)
     * to verify tied rate-2 survival after n=519 (>512) in-place compaction */
    char pad[80];
    memset(pad, 'p', sizeof(pad) - 1);
    pad[sizeof(pad) - 1] = '\0';
    const char *ref_pad = "pppppppppp";
    char kbuf[110];
    char pat0[128];
    int ref_res[600] = {0};
    {
      bishfpm_t *ref = bishfpm_create_with_options(&lc, &lo);
      assert(ref);
      for (int i = 0; i < 2; i++) {
        snprintf(kbuf, sizeof(kbuf), "k%04d_%s", i, ref_pad);
        const char *ev[] = {kbuf, "shared", "tail"};
        assert(bishfpm_add_event(ref, "g", 1000, ev, 3, NULL, NULL) == 0);
      }
      for (int i = 2; i < 519; i++) {
        snprintf(kbuf, sizeof(kbuf), "k%04d_%s", i, ref_pad);
        const char *ev[] = {kbuf, "tail"};
        assert(bishfpm_add_event(ref, "g", 1000, ev, 2, NULL, NULL) == 0);
      }
      snprintf(kbuf, sizeof(kbuf), "k%04d_%s", 0, ref_pad);
      const char *rep[] = {kbuf, "shared", "tail"};
      assert(bishfpm_add_event(ref, "g", 1000, rep, 3, NULL, NULL) == 0);
      assert(bishfpm_add_event(ref, "g", 1000, rep, 3, NULL, NULL) == 0);
      for (int i = 520; i < 1120; i++) {
        snprintf(kbuf, sizeof(kbuf), "k%04d_%s", i, ref_pad);
        const char *ev[] = {kbuf, "tail"};
        assert(bishfpm_add_event(ref, "g", 1000, ev, 2, NULL, NULL) == 0);
      }
      bishfpm_count_bounds_t rb;
      for (int i = 0; i < 600; i++) {
        snprintf(pat0, sizeof(pat0), "k%04d_%s\037tail", 520 + i, ref_pad);
        assert(bishfpm_pattern_bounds(ref, "g", pat0, 1000, &rb));
        ref_res[i] = rb.resident;
      }
      bishfpm_free(ref);
      clean();
    }

    bishfpm_t *le = bishfpm_create_with_options(&lc, &lo);
    assert(le);
    /* fill 520 entries (> 512): first two 3-item events share {shared, tail}
     * so they also populate a 2-item intersection; remaining 517 2-item events
     * fill the heap to k=520 with live bytes <= 3/4 of initial str_cap */
    for (int i = 0; i < 2; i++) {
      snprintf(kbuf, sizeof(kbuf), "k%04d_%s", i, pad);
      const char *ev[] = {kbuf, "shared", "tail"};
      assert(bishfpm_add_event(le, "g", 1000, ev, 3, NULL, NULL) == 0);
    }
    for (int i = 2; i < 519; i++) {
      snprintf(kbuf, sizeof(kbuf), "k%04d_%s", i, pad);
      const char *ev[] = {kbuf, "tail"};
      assert(bishfpm_add_event(le, "g", 1000, ev, 2, NULL, NULL) == 0);
    }
    /* repeat a 3-item event whose root and 2-item intersection are both
     * resident (multi-candidate all-resident batch); str_pool must not grow */
    bishfpm_memory_stats_t lm;
    bishfpm_get_memory_stats(le, &lm);
    bishfpm_pattern_pressure_t pbefore = {0}, pafter = {0};
    assert(bishfpm_get_pattern_pressure(le, "g", &pbefore));
    snprintf(kbuf, sizeof(kbuf), "k%04d_%s", 0, pad);
    const char *rep[] = {kbuf, "shared", "tail"};
    assert(bishfpm_add_event(le, "g", 1000, rep, 3, NULL, NULL) == 0);
    assert(bishfpm_add_event(le, "g", 1000, rep, 3, NULL, NULL) == 0);
    bishfpm_memory_stats_t lm2;
    bishfpm_get_memory_stats(le, &lm2);
    assert(lm2.current_bytes == lm.current_bytes);
    assert(bishfpm_get_pattern_pressure(le, "g", &pafter));
    assert(pafter.resident_updates >= pbefore.resident_updates + 4);

    /* churn 600 replacements (> k=520, forcing multiple n=519 > 512 in-place
     * compactions while evicting tied rate-2 entries whose heap[] order differs
     * from str_off order) without growing str_pool or changing tied survival */
    for (int i = 520; i < 1120; i++) {
      snprintf(kbuf, sizeof(kbuf), "k%04d_%s", i, pad);
      const char *ev[] = {kbuf, "tail"};
      assert(bishfpm_add_event(le, "g", 1000, ev, 2, NULL, NULL) == 0);
    }
    bishfpm_memory_stats_t lm3;
    bishfpm_get_memory_stats(le, &lm3);
    assert(lm3.current_bytes == lm.current_bytes);
    assert(bishfpm_get_pattern_pressure(le, "g", &press));
    assert(press.rejected_updates == 0);
    /* verify higher-rate entries AND exact survival of all 600 replacement
     * entries (including tied rate-2 evictions across compaction) match the
     * uncompacted reference heap bit-for-bit */
    snprintf(pat0, sizeof(pat0), "k%04d_%s\037shared\037tail", 0, pad);
    bishfpm_count_bounds_t lb;
    assert(bishfpm_pattern_bounds(le, "g", pat0, 1000, &lb) && lb.resident &&
           lb.lower >= 3.0);
    assert(bishfpm_pattern_bounds(le, "g", "shared\037tail", 1000, &lb) &&
           lb.resident && lb.lower >= 3.0);
    int tied_alive = 0, tied_evicted = 0;
    for (int i = 0; i < 600; i++) {
      snprintf(pat0, sizeof(pat0), "k%04d_%s\037tail", 520 + i, pad);
      assert(bishfpm_pattern_bounds(le, "g", pat0, 1000, &lb));
      assert(lb.resident == ref_res[i]);
      if (lb.resident)
        tied_alive++;
      else
        tied_evicted++;
    }
    assert(tied_alive > 0 && tied_evicted > 0);
    audit(le);
    bishfpm_free(le);
    clean();
  }

  /* P2: large mixed batch exceeding 1433 touched overlay slots must simulate
   * exactly without overflowing into an over-reserved rejection */
  {
    bishfpm_config_t mc = config();
    mc.max_groups = 1;
    mc.max_event_items = 64;
    mc.max_facets_per_group = 1;
    mc.facet_capacity = 1024;
    mc.facet_delimiter = '\0';
    mc.topk_k = 32768;
    mc.min_itemset_order = 2;
    mc.max_itemset_order = 32;
    mc.intersection_capacity = 256;
    mc.max_intersections_per_event = 256;
    mc.min_pattern_rate = 1e100;
    mc.max_memory_bytes = 64U << 20;
    bishfpm_options_t mo = dynamic(0);

    /* 24 items of 63 bytes each -> C(24, 2) = 276 pairs of 128 bytes each,
     * while the 24-item trigger root is 1536 bytes (< 4096) */
    char pad59[60];
    memset(pad59, 'x', sizeof(pad59) - 1);
    pad59[sizeof(pad59) - 1] = '\0';
    char items[24][68];
    const char *trigger[24];
    for (int i = 0; i < 24; i++) {
      snprintf(items[i], sizeof(items[i]), "i%02d_%s", i, pad59);
      trigger[i] = items[i];
    }
    /* 256 filler items (3/4 at 63 B, 1/4 at 62 B) -> C(256, 2) = 32640 pairs
     * averaging 127.5 bytes */
    char fpad[59];
    memset(fpad, 'f', sizeof(fpad) - 1);
    fpad[sizeof(fpad) - 1] = '\0';
    char fpad2[58];
    memset(fpad2, 'g', sizeof(fpad2) - 1);
    fpad2[sizeof(fpad2) - 1] = '\0';
    char fitems[256][68];
    for (int i = 0; i < 256; i++)
      snprintf(fitems[i], sizeof(fitems[i]), "f%03d_%s", i,
               (i % 4 == 0) ? fpad2 : fpad);

    char tpad[42];
    memset(tpad, 't', sizeof(tpad) - 1);
    tpad[sizeof(tpad) - 1] = '\0';

    /* measure exact footprint right before the large mixed batch */
    size_t cap_bytes = 0;
    for (int pass = 0; pass < 2; pass++) {
      if (pass == 1)
        mc.max_memory_bytes = cap_bytes;
      bishfpm_t *me = bishfpm_create_with_options(&mc, &mo);
      assert(me);
      /* 1) 128 top fillers at weight 1 -> heap[0..127] */
      int filled = 0;
      for (int a = 0; a < 256 && filled < 128; a++) {
        for (int b = a + 1; b < 256 && filled < 128; b++) {
          const char *ev[] = {fitems[a], fitems[b]};
          assert(bishfpm_add_event_weighted(me, "g", 1000, ev, 2, 1, NULL,
                                            NULL) == 0);
          filled++;
        }
      }
      /* 2) 256 resident 2-item intersections at weight 2 -> heap[128..383]
       * (256 disjoint subtrees in the 32768-entry min-heap) */
      int pairs = 0;
      for (int a = 0; a < 24 && pairs < 256; a++) {
        for (int b = a + 1; b < 24 && pairs < 256; b++) {
          const char *ev[] = {items[a], items[b]};
          assert(bishfpm_add_event_weighted(me, "g", 1000, ev, 2, 2, NULL,
                                            NULL) == 0);
          pairs++;
        }
      }
      /* 3) 32128 bottom fillers at weight 3 -> heap[384..32511] (also evicts
       * the weight-2 pairs from intersect_index before seeding) */
      int bot = 0;
      for (int a = 0; a < 256 && bot < 32128; a++) {
        for (int b = a + 1; b < 256 && bot < 32128; b++) {
          if (filled > 0) {
            filled--;
            continue;
          }
          const char *ev[] = {fitems[a], fitems[b]};
          assert(bishfpm_add_event_weighted(me, "g", 1000, ev, 2, 3, NULL,
                                            NULL) == 0);
          bot++;
        }
      }
      /* 4) 256 3-item seeds (~175 B each) at weight 5 -> heap[32512..32767]
       * and all 256 slots of intersect_index, leaving ~4 KiB below str_cap */
      char tag[52];
      int seeded = 0;
      for (int a = 0; a < 24 && seeded < 256; a++) {
        for (int b = a + 1; b < 24 && seeded < 256; b++) {
          snprintf(tag, sizeof(tag), "u%03d_%s", seeded, tpad);
          const char *ev[] = {items[a], items[b], tag};
          assert(bishfpm_add_event_weighted(me, "g", 1000, ev, 3, 5, NULL,
                                            NULL) == 0);
          seeded++;
        }
      }
      if (pass == 0) {
        bishfpm_memory_stats_t mm;
        bishfpm_get_memory_stats(me, &mm);
        /* allow seeding peak (intersect pool growth) while still blocking
         * topk str_pool growth (+4 MiB..8 MiB) on the trigger event */
        cap_bytes = mm.peak_bytes;
      } else {
        /* 24-item weight-2 event produces a mixed batch: 1 non-resident root
         * (1536 B replacing a ~127 B filler) + 256 resident pairs at
         * heap[128..383] whose rate increases 2 -> 4 and sifts down 8 disjoint
         * levels (> 1600 overlay slots) without allocating any pool bytes */
        bishfpm_pattern_pressure_t p0 = {0}, p1 = {0};
        assert(bishfpm_get_pattern_pressure(me, "g", &p0));
        assert(bishfpm_add_event_weighted(me, "g", 1000, trigger, 24, 2, NULL,
                                          NULL) == 0);
        assert(bishfpm_get_pattern_pressure(me, "g", &p1));
        assert(p1.rejected_updates == 0);
        assert(p1.replacements == p0.replacements + 1);
        assert(p1.resident_updates >= p0.resident_updates + 256);
      }
      audit(me);
      bishfpm_free(me);
      clean();
    }
  }

  /* P3: post-collection rollback when intersect_collect visits a ghost slot
   * and topk_str_reserve_batch then rejects at the memory cap */
  {
    bishfpm_config_t rc = config();
    rc.max_groups = 1;
    rc.max_event_items = 4;
    rc.max_facets_per_group = 1;
    rc.facet_capacity = 8;
    rc.facet_delimiter = '\0';
    rc.topk_k = 1;
    rc.min_itemset_order = 2;
    rc.max_itemset_order = 4;
    rc.intersection_capacity = 4;
    rc.max_intersections_per_event = 4;
    rc.min_pattern_rate = 1e100;
    rc.max_memory_bytes = 1U << 20;
    bishfpm_options_t ro = dynamic(0);

    const char *abc[] = {"a", "b", "c"};
    const char *xy[] = {"x", "y"};
    char huge1[140], huge2[140];
    memset(huge1, 'z', sizeof(huge1) - 1);
    huge1[sizeof(huge1) - 1] = '\0';
    memset(huge2, 'w', sizeof(huge2) - 1);
    huge2[sizeof(huge2) - 1] = '\0';
    const char *abz[] = {"a", "b", huge1, huge2};

    probe = bishfpm_create_with_options(&rc, &ro);
    assert(probe);
    assert(bishfpm_add_event(probe, "g", 1000, abc, 3, NULL, NULL) == 0);
    assert(bishfpm_add_event_weighted(probe, "g", 1000, xy, 2, 2, NULL, NULL) ==
           0);
    bishfpm_get_memory_stats(probe, &pm);
    base_bytes = pm.current_bytes;
    bishfpm_free(probe);
    clean();

    rc.max_memory_bytes = base_bytes + 128;
    e = bishfpm_create_with_options(&rc, &ro);
    assert(e);
    assert(bishfpm_add_event(e, "g", 1000, abc, 3, NULL, NULL) == 0);
    /* xy evicts abc from topk so abc is a ghost in intersect_index */
    assert(bishfpm_add_event_weighted(e, "g", 1000, xy, 2, 2, NULL, NULL) == 0);
    /* abz (>256 bytes) runs collect_wide_candidates (visiting ghost abc)
     * before topk_str_reserve_batch rejects at the cap */
    assert(bishfpm_add_event_weighted(e, "g", 1000, abz, 4, 5, NULL, NULL) ==
           -1);
    assert(bishfpm_group_rate(e, "g", 1000) == 3.0);
    assert(bishfpm_item_rate(e, "g", huge1, 1000) == 0.0);
    bishfpm_count_bounds_t b;
    assert(bishfpm_pattern_bounds(e, "g", "x\037y", 1000, &b) && b.resident);
    assert(bishfpm_get_pattern_pressure(e, "g", &press));
    assert(press.rejected_updates == 0);
    audit(e);
    bishfpm_free(e);
    clean();
  }
}
int main(void) {
  growth_and_denial();
  group_tables_and_pruning(0);
  group_tables_and_pruning(1);
  marginal_prune_without_allocation();
  pattern_pool_growth_denial();
  injected_failures();
  puts("test_dynamic passed.");
}
