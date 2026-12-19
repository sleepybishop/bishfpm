#include "store_plugin.h"

static bool text_validate(const store_config_t *c) {
  topk_layout_t layout;
  return topk_layout_configured(c->mining->topk_k, c->mining->ewma_half_life_ms,
                                c->sketch_width, &layout);
}
static size_t text_bytes(const store_config_t *c) {
  return topk_max_bytes(c->mining->topk_k, c->mining->ewma_half_life_ms,
                        c->sketch_width);
}
static bool text_create(store_t *s, bishfpm_memory_budget_t *budget) {
  const store_config_t *c = s->config;
  const bishfpm_config_t *cfg = c->mining;
  s->state.text = topk_new_budget(cfg->topk_k, cfg->ewma_half_life_ms,
                                  c->sketch_width, cfg->hash_seed, budget);
  return s->state.text != NULL;
}
static void text_destroy(store_t *s) {
  bishfpm_topk_free(s->state.text);
  s->state.text = NULL;
}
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
                            s->config->mining->topk_k,
                            bishfpm_topk_storage_bytes(s->state.text)};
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
