# Design and operating contract

`bishfpm` tracks emerging and recurring combinations of categorical attributes
within groups. Each group owns its own decayed group counters, per-facet Stage 1
Filtered Space-Saving (FSS) summaries, Stage 2 pattern store, bounded
intersection shadow index, and cooldown table. The engine turns incoming events
into count updates and synchronous alerts; the application chooses the groups,
thresholds, and meaning of those alerts.

## Event processing

```mermaid
flowchart TD
    A["Incoming event"] --> B["Validate, sort, and deduplicate items"]
    B --> C["Reserve group and per-facet FSS summaries"]
    C --> D["Stage 1: update facets (with undo log) & select elevated set E"]
    D --> E["Collect E ∩ R, plugin prepare_event, order/length check, exact pool reserve"]
    E -->|Rejected| R["Undo facet mutations, reclaim new facets, cancel store"]
    E -->|Accepted| F["Commit group counters and Stage 2 store updates (E and E ∩ R)"]
    F --> G["Resolve live store counts and optional inherited support"]
    G --> H["Check promotion, closure, lift, subset suppression and cooldown"]
    H --> I["Deliver synchronous callbacks"]
    I --> J["Refresh the shadow index and return the alert count"]
```

Every fallible reservation and preflight check completes before group counters
or pattern stores are committed:

1. **Input preparation:** Validate group key, input width (`max_event_items`),
   and item strings (`<= BISHFPM_MAX_ITEM_LEN`, no `0x1f` unit separator), then
   sort and deduplicate items.
2. **Stage 1 (per-facet FSS summaries):** Route each item by prefix before
   `facet_delimiter` (default `'='`; `'\0'` uses a single facet) into a bounded
   FSS facet storing fast and slow EWMA counters. Single-pass facet updates run
   with an exact swap-trail undo log whenever a later check can reject the
   event. Items passing `item_rate_threshold`, optional `item_share_threshold`,
   and the configured `surge_mode` gate form the sorted elevated set $E$.
3. **Preflight & exact reservation:**
   - When $E$ fits order (`min_itemset_order..max_itemset_order`) and length
     (`BISHFPM_MAX_PATTERN_LEN`), the engine serializes $E$ and collects up to
     `max_intersections_per_event` unique proper intersections $E \cap R$ from
     the shadow index without mutating the store or index.
   - Custom store plugins receive both the coalesced set $E$ and the exact
     host-selected candidate list in `prepare_event()`.
   - Events whose elevated set $E$ exceeds `max_itemset_order` or whose
     canonical encoding exceeds `BISHFPM_MAX_PATTERN_LEN` are rejected.
   - Built-in text stores simulate the candidate batch over a sparse overlay of
     the top-k heap to reserve `str_pool` space only for genuine peak growth, so
     resident updates and fitting replacements succeed even at `max_memory_bytes`.
   - Any rejection at this stage replays the Stage 1 swap-trail undo log in
     reverse (restoring exact heap order, sketch cells, and watermarks),
     reclaims newly created facet slots, cancels any plugin reservation, and
     frees a newly created group.
4. **Stage 2 (commit, update, suppress, notify):**
   - Update the pattern store once for $E$ and each collected intersection
     $E \cap R$. Resolve residency after all updates, since a later candidate
     can evict an earlier one. Resolve any inherited evidence while the
     previous shadow index is still available.
   - Evaluate promotion, closure suppression (`closure_ratio`), lift
     (`min_lift`), active subset suppression (`subsumption_ratio`), and
     cooldowns from largest candidate to smallest, delivering synchronous
     callbacks. Refresh the shadow index with surviving candidates afterward.

## Counts and time

All count thresholds and query results use exponentially decayed counts. With
half-life $H$ and $\lambda = \ln(2) / H$, event weights $w_i$ at times $t_i$
contribute to the count at time $T$:

```text
decay(dt) = exp(-lambda * dt) = 2^(-dt / H)
C(T)      = sum_i(w_i * decay(T - t_i))
```

Times and half-life are in milliseconds. After one half-life, a contribution of
10 becomes 5. Exponential decay permits an incremental update without retaining
events: advance the previous count by multiplying by `decay(dt)`, then add the
new weight. At a common time, aging multiplies counts and their error bounds by
the same positive factor, preserving inequalities and count ratios until new
input or pruning changes them.

### Relating counts to arrival rates

For an unfiltered counter receiving stationary Poisson arrivals at $r$ events
per second with unit weights, the steady-state moments are:

```text
E[C]   = r * H / (1000 * ln(2))
Var[C] = r * H / (2000 * ln(2))
```

A longer half-life accumulates more mass and responds more slowly to changes.
Periodic arrivals with spacing $d$ ms have steady-state post-arrival count
$1 / (1 - \exp(-\lambda d))$.

### Watermarks and late input

Each group maintains a monotonic watermark. Accepted events and successful
maintenance advance it; queries, rejected events, and no-op calls do not.
Timestamp zero is valid. Late events are discounted to the watermark separately
under the fast half-life and (when surge gating is enabled) slow half-life
before updating counters. Very late events whose fast contribution underflows to
zero still apply any positive slow-baseline contribution to both group and item
slow counters so they cannot create false share surges. Callback timestamps use
the effective group watermark.

Queries before the watermark clamp to it; future queries decay state without
advancing the watermark. Engine event weights are integers through `UINT32_MAX`.
Standalone floating weight APIs require finite, nonnegative weights and a
finite, positive half-life.

## How the two stages work together

### Stage 1: Per-facet FSS summaries and surge gating

Each group holds up to `max_facets_per_group` facets (facet `0` for unprefixed
items plus up to `max_facets_per_group - 1` dynamically assigned facet-prefix
summaries, e.g., `country=`, `tls=`, `asn=`). Each facet is a bounded FSS
summary of `facet_capacity` resident entries and `4 * facet_capacity` sketch
cells. Partitioning by facet prefix isolates high-cardinality fields (such as
request or user IDs) from low-cardinality fields so noisy fields cannot evict
stable attributes. Prefixes arriving after all facet slots are active are
dropped cleanly without rejecting the event; `bishfpm_prune` reclaims idle
prefix facets so ephemeral prefixes cannot permanently wedge the table.

Each facet entry maintains both a fast lower/upper bound (at
`ewma_half_life_ms`) and a slow baseline rate (at `baseline_half_life_ms`, which
auto-scales to `10 * ewma_half_life_ms` when set to `0` and surge gating is
enabled). Let $s_f = \text{fast\_lower} / G_f$ and $b = \text{slow\_rate} / G_s$
denote an item's conservative fast share and baseline slow share within the
group. An item elevates into $E$ when:

1. `fast_lower >= item_rate_threshold`
2. `item_share_threshold == 0` or `s_f >= item_share_threshold`
3. The configured `surge_mode` passes:
   - `BISHFPM_SURGE_BURST` (default): explicit burst mixture model derived from
     Stage 2 support thresholds, with no separate surge-ratio knob. A promoted
     pattern requires share at least
     $q = \max(\texttt{promotion\_fraction},\ \texttt{min\_pattern\_rate} / G_f)$;
     Stage 1 uses pre-promotion bar $q_1 = \frac{1}{2} q$ so bursts at
     `promotion_fraction` clear Stage 1 before the slow baseline absorbs them
     and give Stage 2 time to accumulate. Under a burst accounting for fraction
     $q_1$ of current traffic where every burst event carries $x$ and remaining
     traffic carries $x$ at baseline share $b$, the expected share is
     $s_f \ge (1 - q_1) b + q_1 = b + q_1 (1 - b)$. Always-on items ($b \approx 1$)
     have no remaining headroom and stay filtered out, while common attributes
     (e.g., $b = 0.60$) can still elevate without hitting a multiplicative ratio
     ceiling. Requires `promotion_fraction > 0` or `min_pattern_rate > 0`.
     Note that attributes near $b \approx 0.99$ have very small headroom
     $1 - b$, so small fluctuations can briefly cross $b + q_1(1 - b)$.
   - `BISHFPM_SURGE_SHARE`: `item_surge_ratio == 0` or
     `s_f / b >= item_surge_ratio` — multiplicative share lift over baseline.
   - `BISHFPM_SURGE_VELOCITY`: `item_surge_ratio == 0` or
     `(fast_lower / slow_rate) * warmup_factor >= item_surge_ratio` — debiased
     per-item arrival-rate acceleration, independent of total group volume.
   - `BISHFPM_SURGE_NONE`: disables surge gating (static thresholds only).

### Stage 2: Direct coalescing and CICLAD intersections

All elevated items from an event coalesce directly into one sorted pattern $E$
(up to `max_itemset_order`, max `128`). Because Stage 2 does not enumerate
combinatorial subsets, a 36-field event with 9 surging attributes produces a
single 9-item root candidate instead of $\binom{9}{2} + \binom{9}{3} + \dots$
subsets.

To handle noisy or overlapping events where extra elevated items co-occur with
a recurring sub-pattern, each group maintains an optional bounded shadow index
(`intersection_capacity` resident patterns, inverted bitset per item hash).
Before upserting $E$, `intersect_collect` inspects $E$'s items against
currently resident patterns $R$ without mutating the index, recording any stale
ghost slots for post-commit eviction, and produces up to
`max_intersections_per_event` unique proper intersections $E \cap R$ of order
$\ge \text{min\_itemset\_order}$, prioritized by largest overlap and highest
decayed store support.

### Genitor inheritance

`enable_genitor_inheritance` defaults to `false`. With a supporting store and
both intersection limits positive, enabling it lets a newly admitted pattern
use earlier evidence from a strict superset (its *genitor*). This applies to
the root $E$ as well as proper intersections. For example, if a changing
field no longer passes Stage 1, the remaining fields may form a new root.

Among eligible resident supersets in the index, the engine takes the largest
pre-event effective support $P$. Summing parents could count the same event
more than once. Given current event weight $w$ and post-update store support
$S$, the additional support on admission is $\max(0, P + w - S)$. This credits
only the part the store does not already cover. During residency, the extra
support decays with the fast half-life. Increases in the store lower bound
beyond its decayed previous value plus the new weight reduce that extra support.

The shadow index retains this evidence. A slot eviction can remove it even
while the store still tracks the pattern. The store receives only evaluated
updates. Intersection ranking and index eviction use store support, so an
inherited count cannot raise a candidate's priority. With inheritance enabled,
the engine may inspect more parents after the output cap is reached to find
stronger evidence for an already selected candidate. It never adds candidates
beyond the cap.

### Support, share, lift, and suppression

Let $G$ be the decayed group count, $I_i$ the item fast upper counts, and $L$
the effective support used for an alert. The store contribution is the
certified lower bound, matching evidence for evidence-backed heuristic stores,
or the estimate for legacy heuristic stores.

```text
absolute support         = L = pattern_rate + inherited_lower_bound
group share              = L / G
independence expectation = G * product_i(I_i / G)
lift                     = L / independence expectation
```

Lift defaults to `1.0` for singletons or nonpositive count inputs, uses scaled
arithmetic to avoid intermediate underflow, and reports `+infinity` above the
double range. Lift uses the maintained Stage 1 marginals (including FSS upper
bounds and any effects of marginal pruning); it does not establish statistical
significance or a change from past behavior.

Promotion requires `L >= min_pattern_rate` and `L / G >= promotion_fraction`.
Promoted candidates then pass through:

1. **Closure suppression (`closure_ratio > 0`):** Suppress a smaller candidate
   in the same event when a resident strict superset candidate has
   `sup_lower >= closure_ratio * cand_lower` using effective support. If a
   candidate was admitted with a genitor, a live parent may also suppress it
   when the parent meets both promotion thresholds and its current support
   lies between `closure_ratio * L` and $L$, inclusive.
2. **Lift (`min_lift > 0`):** Require `lift >= min_lift`.
3. **Subset suppression (`subsumption_ratio > 0`):** Suppress a candidate if a
   resident proper subset with an active cooldown has `L < subsumption_ratio * P`.
   When both `subsumption_ratio` and `closure_ratio` are positive,
   `subsumption_ratio <= closure_ratio` is required.
4. **Cooldown (`trigger_cooldown_ms > 0`):** Suppress repeat alerts for the
   same canonical pattern within the cooldown window. Cooldown storage uses a
   compactable variable-length string pool with a `2x`-sized open-addressed
   index so saturation preserves existing cooldowns without blocking probes.
   Setting `trigger_cooldown_ms = 0` disables both repeat cooldowns and subset
   suppression.

## Input and identity

Events belong to a nonempty group key (`< BISHFPM_MAX_GROUP_KEY_LEN`). Items are
sorted and deduplicated; `NULL` and empty strings are ignored. Valid zero-weight
or empty-input calls return `0` and increment `events_noop` without mutating
state.

Canonical pattern identities join sorted unique items with ASCII unit separator
`0x1f`, which cannot appear inside an item. Use `pattern` (not `formatted`) as
identity; `formatted` is for human-readable display. Representation limits live
in `include/bishfpm_limits.h` (`BISHFPM_MAX_ITEMSET_ORDER = 128`,
`BISHFPM_MAX_ITEM_LEN = 256`, `BISHFPM_MAX_PATTERN_LEN = 4096`).

## Store interface and count uncertainty

Stage 2 submits each evaluated candidate's canonical text identity, discounted
weight, and group watermark to its store. Certified stores (`BISHFPM_STORE_SS`,
`BISHFPM_STORE_FSS`, or certified plugins) return intervals `[lower, upper]`
enclosing the true decayed count of the evaluated candidate stream.
`bishfpm_pattern_bounds` exposes residency, interval bounds, and
whether bounds are known (`known = 1`); `bishfpm_pattern_rate` returns the
upper estimate (or `0` when absent and unknown).

For a certified store, callback fields `pattern_rate` and `pattern_upper_bound`
give the store interval and `pattern_error` gives its width. These remain
comparable to a query during the callback. For example, two direct updates and
ten inherited occurrences can produce an interval of `[2, 2]`, an error of
`0`, `inherited_lower_bound = 10` and `effective_pattern_rate = 12`.
The interval covers only direct evaluations. The effective count has no
separate certified upper bound. With inheritance disabled, the inherited
field is zero and both rates agree.

Heuristic plugins (`bishfpm_heavykeeper_store`, `bishfpm_uss_store`,
`bishfpm_wavingsketch_store`) report `known = 0` with `[0, +infinity]` in
`bishfpm_pattern_bounds`. Stores advertising `BISHFPM_STORE_ALERT_EVIDENCE`
(USS, WavingSketch) separate discovery estimates (`upper`) from matching-update
evidence since admission (`lower`) used for alerts.

## Pruning and group lifetime

`bishfpm_prune(engine, now_ms, min_rate)` retires groups whose decayed count
falls below `min_rate` (freeing all group state without allocating), prunes
weak entries from Stage 1 facets (reclaiming idle prefix facets), prunes Stage 2
pattern stores and synchronizes the shadow intersection index, and compacts
expired cooldown entries while preserving active cooldowns.

## Memory modes and resource limits

All variable-length text storage (`topk` string pool, `intersect` string and
item pools, and per-group cooldown string pool) starts compact and grows with
in-place compaction up to explicit per-structure bounds:

- **Conservative memory mode (default):** Checks the configured worst-case
  payload bound (including concurrent old/new tables during growth or pruning
  and engine workspaces) against `max_memory_bytes` at construction.
- **Dynamic memory mode (`BISHFPM_MEMORY_DYNAMIC`):** Requires the initial
  engine payload to fit, then charges every engine-owned allocation against
  `max_memory_bytes` through an internal ledger. Required reservation denial
  rejects the event atomically before counts or facets change; optional cooldown
  maintenance denial preserves active cooldown protection and may suppress new
  alerts. Dynamic pruning can retire weak groups and items in place without
  allocating replacement tables.

`bishfpm_get_memory_stats` reports current/peak payload, denials, and
budget-rejected events. `bishfpm_get_vocabulary_stats` reports active Stage 1
facet item count (`retained_items`), total facet slot limit
(`max_facets_per_group * facet_capacity`), and remaining slots.
`bishfpm_get_pattern_pressure` reports cumulative Stage 2 store update
breakdowns for built-in SS/FSS engines.

## General-store FSS and dynamic memory options

```c
bishfpm_config_t cfg;
bishfpm_config_default(&cfg);
cfg.max_groups = 1000;
cfg.max_memory_bytes = 64U << 20;

bishfpm_options_t options;
bishfpm_options_default(&options);
options.store = BISHFPM_STORE_FSS;
options.sketch_width = 256;
options.memory_mode = BISHFPM_MEMORY_DYNAMIC;
bishfpm_t *engine = bishfpm_create_with_options(&cfg, &options);
/* check engine for NULL, then ingest events as usual */
```

Run `./t/00util/bench_general 3000 42` for an SS vs. FSS comparison under equal
store byte budgets with an independent long-double count oracle, or
`./t/00util/bench_wide` to compare all five stores on 36-field wide events with
9-item bursts.

### Measuring inheritance

Run `make t/00util/bench_genitor && ./t/00util/bench_genitor`. Each CSV row
summarizes 60 independent bursts. Paired runs alternate which mode goes first
and use the same input, default burst gate and default support thresholds.
Each burst follows 100 background events spaced one second apart.

- `short_shift` changes one field after 8–10 events and ends after 11–15.
- `long_shift` changes it after 11–40 events and continues to 60.
- `rotation` cycles through eight values that stay below the item threshold.
- `overlap` varies six binary fields over 96 events. `overlap_subsumption`
  replays those inputs with `subsumption_ratio = 0.85` to measure how active
  subset alerts affect repeats.

`recall` is the fraction of bursts with an alert containing all three planted
items. `core_recall` requires exactly those items. `mean_first_ms` and
`mean_core_ms` measure time from burst onset among detections of each kind,
with `-1` for no detections. Compare latency alongside recall because missed
bursts do not contribute to the means. `redundant_alerts` counts every matching
alert after the first in each burst, including alerts for distinct variants.
`other_alerts` counts all remaining nonmatching alerts during bursts.
`events_per_second` times burst ingestion and callbacks, excluding baseline
warmup, trace construction and engine setup.

## Ownership and concurrency

Callbacks run synchronously with borrowed pointers; copy any fields needed
after return. Read-only queries are permitted during callbacks. Nested
ingestion returns `-1` (`reentrant`); `bishfpm_prune` and `bishfpm_free` during
ingestion are ignored. Serialize all external access to an engine instance.
State is strictly in memory.

## API reference

- `include/bishfpm.h`: core engine configuration, ingestion, pruning, queries, and diagnostics.
- `include/bishfpm_store_plugin.h`: v2 custom pattern store descriptor ABI (`BISHFPM_STORE_ABI_V2`).
- `include/bishfpm_heavykeeper.h`, `include/bishfpm_uss.h`, `include/bishfpm_wavingsketch.h`: built-in experimental store plugins.
- `include/bishfpm_lowlevel.h`: standalone `bishfpm_pair_counter_t`, `bishfpm_topk_t`, `bishfpm_rate_t`, `bishfpm_rate_table_t`, hashing, itemset serialization, and arenas.
