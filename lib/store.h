#ifndef BISHFPM_STORE_H
#define BISHFPM_STORE_H

#include "bishfpm.h"
#include "internal.h"

/* cold store operations; candidate loops bind the typed state directly */
typedef struct store_config store_config_t;
typedef struct store store_t;
typedef struct {
  topk_result_t count;
  bool known;
} store_result_t;
typedef struct {
  size_t residents, capacity, bytes;
} store_snapshot_t;
typedef struct {
  void *token;
} store_reservation_t;
typedef struct {
  bool (*validate)(const store_config_t *);
  size_t (*bytes)(const store_config_t *);
  bool (*create)(store_t *, bishfpm_memory_budget_t *);
  void (*destroy)(store_t *);
  store_result_t (*query_text)(const store_t *, const char *, uint64_t);
  size_t (*prune)(store_t *, uint64_t, double);
  store_snapshot_t (*snapshot)(const store_t *);
} store_ops_t;
struct store_config {
  const store_ops_t *ops;
  const bishfpm_config_t *mining;
  uint32_t sketch_width;
  void *extension;
};
struct store {
  const store_config_t *config;
  union {
    bishfpm_topk_t *text;
    void *extension;
  } state;
  bishfpm_arena_t *arena;
};

BISHFPM_PRIVATE extern const store_ops_t store_text_ops;
BISHFPM_PRIVATE void store_commit(store_t *, store_reservation_t *);
BISHFPM_PRIVATE void store_cancel(store_t *, store_reservation_t *);
BISHFPM_PRIVATE void store_finish(store_t *, store_reservation_t *);
#endif
