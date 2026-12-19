#include "store_plugin.h"

static bool text_validate(const store_config_t *c) {
  topk_layout_t layout;
  return topk_layout_configured(c->mining->topk_k, c->mining->ewma_half_life_ms,
                                c->sketch_width, &layout);
}
static size_t text_bytes(const store_config_t *c) {
  topk_layout_t layout;
  size_t bytes;
  return topk_layout_configured(c->mining->topk_k, c->mining->ewma_half_life_ms,
                                c->sketch_width, &layout) &&
                 size_add(sizeof(bishfpm_arena_t), layout.arena_bytes, &bytes)
             ? bytes
             : SIZE_MAX;
}
static bool text_create(store_t *s, bishfpm_memory_budget_t *budget) {
  const store_config_t *c = s->config;
  const bishfpm_config_t *cfg = c->mining;
  topk_layout_t layout;
  if (!topk_layout_configured(cfg->topk_k, cfg->ewma_half_life_ms,
                              c->sketch_width, &layout))
    return false;
  s->arena = arena_new_budget(layout.arena_bytes, budget);
  if (!s->arena)
    return false;
  s->state.text = c->sketch_width
                      ? bishfpm_topk_new_fss_arena(
                            s->arena, cfg->topk_k, cfg->ewma_half_life_ms,
                            c->sketch_width, cfg->hash_seed)
                      : bishfpm_topk_new_arena(s->arena, cfg->topk_k,
                                               cfg->ewma_half_life_ms);
  if (!s->state.text)
    return false;
  bishfpm_topk_set_seed(s->state.text, cfg->hash_seed);
  return true;
}
static void text_destroy(store_t *s) { bishfpm_arena_free(s->arena); }
static store_result_t text_query(const store_t *s, const char *key,
                                 uint64_t now) {
  topk_result_t r = topk_query_result(s->state.text, key, now);
  return (store_result_t){r, r.present || s->config->sketch_width != 0};
}
static size_t text_prune(store_t *s, uint64_t now, double cutoff) {
  return bishfpm_topk_prune(s->state.text, now, cutoff);
}
static store_snapshot_t text_snapshot(const store_t *s) {
  return (store_snapshot_t){bishfpm_topk_count(s->state.text),
                            s->config->mining->topk_k, text_bytes(s->config)};
}
const store_ops_t store_text_ops = {text_validate, text_bytes, text_create,
                                    text_destroy,  text_query, text_prune,
                                    text_snapshot};
void store_commit(store_t *s, store_reservation_t *r) {
  if (s->config->extension) {
    store_extension_t *x = s->config->extension;
    x->descriptor.commit_prepared(s->state.extension, r->token);
  }
}

void store_cancel(store_t *s, store_reservation_t *r) {
  if (s->config->extension) {
    store_extension_t *x = s->config->extension;
    x->descriptor.cancel_event(s->state.extension, r->token);
  }
}
void store_finish(store_t *s, store_reservation_t *r) {
  if (s->config->extension) {
    store_extension_t *x = s->config->extension;
    x->descriptor.finish_event(s->state.extension, r->token);
  }
}
