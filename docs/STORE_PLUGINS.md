# Writing a pattern store

`bishfpm_store_plugin.h` lets applications supply a custom pattern store to
`bishfpm_create_with_store` without changing Stage 1 facets, CICLAD
intersection indexing, or notification policy. Plugins are synchronous
in-process C objects; see `examples/exact_store.{c,h}` and
`examples/store_plugin.c` for a minimal implementation using only public headers.

## Descriptor and capabilities

Pass `bishfpm_create_with_store(cfg, engine_opts, descriptor, settings, size)`.
The engine requires `abi_version == BISHFPM_STORE_ABI_V2` (`2U`), copies the v2
descriptor prefix (`BISHFPM_STORE_DESCRIPTOR_V2_SIZE`), and calls `clone_config`
so caller inputs can be freed immediately after construction.
`notification_capacity` in `engine_opts` sizes cooldown storage
(`next_pow2(2 * n)`, growth cap `max(initial, 2048)`) and replaces `cfg.topk_k`;
store residency capacity belongs in `settings`.

Each descriptor uses `BISHFPM_STORE_TEXT` and selects one estimate mode:

| Flag / representation | Contract |
| --- | --- |
| `BISHFPM_STORE_TEXT` | Implements `update_text` / `query_text` over canonical NUL-terminated itemsets (`<= BISHFPM_MAX_PATTERN_LEN`). Advertises supported orders (`1..BISHFPM_MAX_ITEMSET_ORDER`) in `plan`. |
| `BISHFPM_STORE_RESIDENT_BOUNDS` | Certified interval store (`0 <= lower <= upper`, finite, `known = 1`). Optional `BISHFPM_STORE_ABSENT_BOUNDS` when absent keys also have certified upper bounds. |
| `BISHFPM_STORE_HEURISTIC_ESTIMATES` | Uncertified estimate store (`known = 0`, `lower = 0`, finite `upper >= 0`). Public bounds report `known = 0` with `[0, +infinity]`. |
| `BISHFPM_STORE_ALERT_EVIDENCE` | Requires `BISHFPM_STORE_HEURISTIC_ESTIMATES`. `upper` holds the discovery estimate. `lower` holds decayed matching-update mass since the resident's latest admission and supplies callback `pattern_rate`. |
| `BISHFPM_STORE_GENITOR_INHERITANCE` | Requires `BISHFPM_STORE_RESIDENT_BOUNDS` or `BISHFPM_STORE_ALERT_EVIDENCE`. Allows the engine to use strict superset evidence when `cfg.enable_genitor_inheritance` is true. |

### Supporting genitor inheritance

The exact example, USS and WavingSketch advertise the capability. HeavyKeeper
supplies only heuristic estimates and is ineligible. A descriptor without the
capability keeps its existing alert policy even when the engine option is on.

Return only store counts from `update_text` and `query_text`. The host uses
the admission outcome to decide when to capture earlier support and accounts
for history already covered by the store. The host tracks that evidence
separately in its bounded index. Callback `inherited_lower_bound` reports the
additional amount, and `effective_pattern_rate` is its sum with `pattern_rate`.
The engine uses this sum for promotion, share, lift, closure and subset
suppression. Store certification and public queries are unchanged. See
[genitor inheritance](DESIGN.md#genitor-inheritance) for decay and eviction.

## Keys, time, and update outcomes

- **Identity ownership**: Text keys passed to `update_text` are borrowed; copy
  them if retained. Treat the supplied 64-bit hash as an accelerator and compare
  full keys on collision.
- **Clocks and decay**: The host clamps timestamps to the group watermark and
  discounts late event weights before calling the store. Do not discount weight
  a second time. Queries and zero effective weights (`BISHFPM_UPDATE_ZERO`) must
  not mutate state, RNGs, or clocks.
- **Outcomes**: Return `BISHFPM_UPDATE_RESIDENT`, `ADMITTED`, `REPLACED`,
  `FILTERED`, `REJECTED` (on guarded numeric overflow), or `ZERO`. Resident
  membership (`resident = 1`) is required for alert promotion.

## Event lifecycle

For each event, after Stage 1 facet gating determines the sorted elevated
set $E$:

1. `prepare_event(group_state, view, &token)`: Return `1` (ok), `0` (capacity
   rejection), or `-1` (allocation failure). `view` contains the post-Stage-1
   coalesced items `E`, their lengths, clamped `time_ms`, already-discounted
   `weight`, configured `min_order` / `max_order`, and (when `E` fits order and
   length limits) the exact host-selected `candidates` / `candidate_lengths` /
   `candidate_count` (root `E` plus shadow-index intersections) that Pass 1 will
   update. Perform all fallible per-event reservations here; `view` arrays are
   borrowed for the duration of this call only. If `prepare_event` returns `0`
   or `-1`, the host rolls back Stage 1 facet mutations atomically.
2. Order/length preflight: If `E` exceeds `max_itemset_order` or
   `BISHFPM_MAX_PATTERN_LEN`, the host calls `cancel_event(group_state, token)`
   and rolls back Stage 1 facet state.
3. `commit_prepared(group_state, token)`: Commits the reservation. Commit,
   candidate updates (`E` plus up to `max_intersections_per_event` proper
   intersections `E ∩ R`), and `finish_event(group_state, token)` cannot fail
   the event.

Stage 2 updates all candidates in pass 1 before running closure suppression and
synchronous notification callbacks in pass 2 (largest to smallest); callbacks
can query the engine during delivery.

## Memory and maintenance

- **Host allocator**: Allocate all cloned config, group state, and tokens via
  `bishfpm_store_host_t` (`allocate`, `allocate_zeroed`, `release` with exact
  byte size). Failed `clone_config` or `create` calls must free any partial
  allocations before returning `0`.
- **Sizing (`plan`)**: Report `engine_peak_bytes` and `group_peak_bytes`
  (including transient reservation/maintenance buffers). Conservative memory
  mode requires finite bounds; dynamic mode allows `SIZE_MAX` and enforces the
  budget on each allocation.
- **Pruning**: `prune(state, now_ms, min_rate)` must not require new allocations
  and must preserve any absent-history upper bounds.
