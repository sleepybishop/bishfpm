#include "store_twins.h"

typedef struct {
  twin_options_t options;
  bishfpm_config_t mining;
} config_t;
typedef struct {
  const config_t *config;
  bishfpm_store_host_t host;
  bishfpm_arena_t arena;
  bishfpm_topk_t *text;
} state_t;
static size_t layout(const config_t *c) {
  topk_layout_t l;
  return topk_layout_configured(c->options.capacity,
                                c->mining.ewma_half_life_ms, c->options.width,
                                &l)
             ? l.arena_bytes
             : 0;
}
static int plan(const bishfpm_config_t *m, const void *raw, size_t n,
                bishfpm_store_plan_t *out) {
  if (!m || !raw || !out || n != sizeof(twin_options_t))
    return 0;
  const twin_options_t *o = raw;
  config_t c = {*o, *m};
  size_t bytes = layout(&c);
  if (o->kind > 1 || !bytes)
    return 0;
  *out = (bishfpm_store_plan_t){sizeof(config_t),
                                sizeof(state_t) + bytes,
                                1,
                                BISHFPM_MAX_ITEMSET_ORDER,
                                {0, 0}};
  return 1;
}
static int clone(const bishfpm_store_host_t *h, const bishfpm_config_t *m,
                 const void *raw, size_t n, void **out) {
  (void)n;
  config_t *c = h->allocate(h->context, sizeof(*c));
  if (!c)
    return 0;
  c->options = *(const twin_options_t *)raw;
  c->mining = *m;
  *out = c;
  return 1;
}
static void destroy_config(const bishfpm_store_host_t *h, void *p) {
  h->release(h->context, p, sizeof(config_t));
}
static void destroy(const bishfpm_store_host_t *h, void *raw) {
  state_t *s = raw;
  h->release(h->context, s->arena.base, layout(s->config));
  h->release(h->context, s, sizeof(*s));
}
static int create(const bishfpm_store_host_t *h, const void *raw, void **out) {
  const config_t *c = raw;
  state_t *s = h->allocate_zeroed(h->context, 1, sizeof(*s));
  if (!s)
    return 0;
  s->config = c;
  s->host = *h;
  size_t bytes = layout(c);
  s->arena.base = s->arena.beg = h->allocate(h->context, bytes);
  if (s->arena.base) {
    s->arena.end = s->arena.base + bytes;
    s->text =
        c->options.width
            ? bishfpm_topk_new_fss_arena(&s->arena, c->options.capacity,
                                         c->mining.ewma_half_life_ms,
                                         c->options.width, c->mining.hash_seed)
            : bishfpm_topk_new_arena(&s->arena, c->options.capacity,
                                     c->mining.ewma_half_life_ms);
  }
  if (!s->text) {
    destroy(h, s);
    return 0;
  }
  bishfpm_topk_set_seed(s->text, c->mining.hash_seed);
  *out = s;
  return 1;
}
static int prepare(void *raw, const bishfpm_store_event_t *e, void **token) {
  (void)e;
  *token = raw;
  return 1;
}
static void cancel(void *raw, void *token) {
  (void)raw;
  (void)token;
}
static void commit(void *raw, void *token) {
  (void)raw;
  (void)token;
}
static void finish(void *raw, void *token) {
  (void)raw;
  (void)token;
}
static bishfpm_store_count_t count(topk_result_t r, bool known, double weight) {
  uint32_t outcome = !weight         ? BISHFPM_UPDATE_ZERO
                     : !r.accepted   ? BISHFPM_UPDATE_REJECTED
                     : r.was_present ? BISHFPM_UPDATE_RESIDENT
                     : r.replaced    ? BISHFPM_UPDATE_REPLACED
                     : r.present     ? BISHFPM_UPDATE_ADMITTED
                                     : BISHFPM_UPDATE_FILTERED;
  return (bishfpm_store_count_t){r.lower, r.upper, r.present,
                                 known,   outcome, 0};
}
static bishfpm_store_count_t update_text(void *raw, const char *key, size_t n,
                                         uint64_t hash, double w,
                                         uint64_t now) {
  (void)hash;
  state_t *s = raw;
  topk_result_t r = topk_add_sized(s->text, key, n, w, now);
  return count(r, r.present || s->config->options.width, w);
}
static bishfpm_store_count_t query_text(const void *raw, const char *key,
                                        size_t n, uint64_t hash, uint64_t now) {
  (void)n;
  (void)hash;
  const state_t *s = raw;
  topk_result_t r = topk_query_result(s->text, key, now);
  return count(r, r.present || s->config->options.width, 0);
}
static size_t prune(void *raw, uint64_t now, double cutoff) {
  state_t *s = raw;
  return bishfpm_topk_prune(s->text, now, cutoff);
}
static void snapshot(const void *raw, bishfpm_store_snapshot_t *out) {
  const state_t *s = raw;
  *out = (bishfpm_store_snapshot_t){
      s->text->heap_size, s->config->options.capacity, {0, 0, 0, 0}};
}
const bishfpm_store_descriptor_t twin_text_store = {
    BISHFPM_STORE_ABI_V2,
    sizeof(bishfpm_store_descriptor_t),
    BISHFPM_STORE_TEXT,
    0,
    BISHFPM_STORE_RESIDENT_BOUNDS | BISHFPM_STORE_ABSENT_BOUNDS |
        BISHFPM_STORE_GENITOR_INHERITANCE,
    {0, 0},
    plan,
    clone,
    destroy_config,
    create,
    destroy,
    prepare,
    cancel,
    commit,
    finish,
    update_text,
    query_text,
    prune,
    snapshot};
