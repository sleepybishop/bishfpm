# bishfpm

Boundary-Independent Streaming Heuristic Frequent Pattern Mining.

A compact C library for finding emerging and recurring multi-attribute
combinations in wide event streams. It tracks each group independently, gives
recent events more weight, separates surging attributes from steady background
traffic, and calls your code when a combination meets configured count and share
thresholds. Memory and per-event work have explicit budgets.

Counts are approximate. Your application decides what a frequent pattern means
and whether it warrants action.

## Why bishfpm

Single-attribute counts miss multi-field correlations: requests may share a TLS
fingerprint, ASN, route, device, and country while rotating IPs, or failed
checkouts may cluster across several attributes at once. `bishfpm` surfaces
wide combinations like these as events arrive, within fixed resource limits.

Unlike offline itemset miners (such as Apriori or FP-Growth) that scan static
datasets, or combinatorial stream miners whose candidate count explodes as
$O(\binom{m}{k})$ on wide events, `bishfpm` uses a two-stage coalescing pipeline
in an embeddable C library:

- **Stage 1 — Per-facet summaries and surge gating.** Each attribute is routed
  by facet prefix (such as `country=`, `tls=`, `asn=`) into a bounded Filtered
  Space-Saving (FSS) facet maintaining both a fast and slow EWMA. Only items
  passing the configured count, share, and fast-vs-slow surge gates advance.
- **Stage 2 — Wide coalescing and bounded intersections.** Elevated items from
  an event coalesce directly into a single candidate pattern $E$ (up to 128
  items), avoiding subset explosion. A bounded inverted-bitset shadow index
  (inspired by CICLAD) intersects $E$ against resident patterns $R$ to recover
  overlapping sub-patterns $E \cap R$ even when extra noisy fields tag along,
  while closure suppression filters redundant sub-patterns.
- **Continuous time decay.** Counts use an exponential half-life in milliseconds,
  so older events gradually lose weight without a fixed time-window cutoff or
  reset. Recent activity matters more without retaining raw event history.
- **Per-group alert rules.** Each tenant, storefront, or other group has its own
  facets, pattern store, and notification state. Alerts require both a minimum
  decayed pattern count and a minimum share of the group's decayed event count,
  with optional lift thresholds, closure/subset suppression, and cooldowns.
- **Explicit resource limits.** Group, facet, resident-pattern,
  intersection, and cooldown capacities bound retained state alongside the
  library memory budget.

The tradeoff is incomplete pattern history and discovery: Stage 1 gates omit
occurrences while items are below their thresholds or not surging, and bounded
stores or intersection caps can miss patterns under heavy pressure.

See [`docs/PRIOR_ART.md`](docs/PRIOR_ART.md) for the algorithm lineage and
related work, and [`docs/DESIGN.md`](docs/DESIGN.md) for counting and resource
guarantees.

## Applications

The frequent-pattern techniques used here have been applied to fraud
detection [1], anomaly isolation [2], and DDoS protection. For example,
Cloudflare describes generating fingerprint combinations from sampled traffic,
using a streaming algorithm to select those with the most matches, and
activating mitigation when thresholds are exceeded [3]. The common idea is to
uncover recurring combinations of attributes that reveal meaningful patterns
despite variation in individual events.

## References

1. Seeja, K. R., and Zareapoor, M. (2014). “[FraudMiner: A Novel Credit Card Fraud Detection Model Based on Frequent Itemset Mining](https://pmc.ncbi.nlm.nih.gov/articles/PMC4180893/).” *The Scientific World Journal*.
2. “[Automating Root-Cause Analysis of Network Anomalies using Frequent Itemset Mining](https://conferences.sigcomm.org/sigcomm/2010/papers/sigcomm/p467.pdf).” *ACM SIGCOMM*, 2010.
3. Yoachimik, O. (2025). “[Defending the Internet: how Cloudflare blocked a monumental 7.3 Tbps DDoS attack](https://blog.cloudflare.com/defending-the-internet-how-cloudflare-blocked-a-monumental-7-3-tbps-ddos/).” *Cloudflare Blog*.

## Quick start

Build on Linux with GCC or Clang and GNU make:

```sh
make -j2 libraries
```

Save this as `example.c`. Steady background traffic (including the always-on
`env=prod` field) stays quiet under the default surge gate, while a sudden burst
sharing five attributes coalesces into a single alert. Timestamps are in
milliseconds.

```c
#include <stdio.h>
#include "bishfpm.h"

static void alert(const char *group, const bishfpm_trigger_t *t, void *unused) {
    (void)unused;
    printf("%s: %s, count %.2f, share %.3f\n",
           group, t->formatted, t->pattern_rate, t->rate_fraction);
}

int main(void) {
    bishfpm_config_t cfg;
    bishfpm_config_default(&cfg);
    bishfpm_t *engine = bishfpm_create(&cfg);
    if (!engine) return 1;

    /* steady background traffic stays quiet */
    const char *countries[] = {"country=CA", "country=DE", "country=JP", "country=GB"};
    const char *routes[] = {"route=/home", "route=/search", "route=/cart", "route=/items"};
    for (uint64_t i = 0; i < 120; i++) {
        const char *bg[] = {"env=prod", countries[i % 4], routes[(i / 4) % 4], "device=desktop"};
        if (bishfpm_add_event(engine, "store_101", i * 500, bg, 4, alert, NULL) < 0) {
            bishfpm_free(engine);
            return 1;
        }
    }

    /* a sudden burst sharing 5 surging attributes coalesces into one alert */
    for (uint64_t i = 0; i < 15; i++) {
        char req[16];
        snprintf(req, sizeof(req), "req=r%llu", (unsigned long long)i);
        const char *burst[] = {
            "env=prod", "country=US", "device=mobile",
            "route=/checkout", "tls=fp99", "asn=AS64500", req
        };
        if (bishfpm_add_event(engine, "store_101", 60000 + i * 50, burst, 7, alert, NULL) < 0) {
            bishfpm_free(engine);
            return 1;
        }
    }
    bishfpm_free(engine);
    return 0;
}
```

```sh
cc -std=c11 -Iinclude example.c ./libbishfpm.a -lm -o example
./example
```

This emits one 5-attribute alert while filtering out both the steady `env=prod`
field and the per-request `req=*` IDs:

```text
store_101: asn=AS64500, country=US, device=mobile, route=/checkout, tls=fp99, count 5.90, share 0.250
```

To track steady (non-surging) patterns instead, set `cfg.surge_mode = BISHFPM_SURGE_NONE`.

Ingestion returns `-1` if the event is rejected, otherwise the number of alert
decisions. Rejected events leave counts, facets, and watermarks unchanged and
can be retried. Callbacks run synchronously; copy any results you want to retain
and serialize access to each engine.

## Configuration

Start with `bishfpm_config_default`, then adjust what your workload needs:

| Setting | Default | Controls |
| --- | --- | --- |
| `ewma_half_life_ms` | `5000` | Fast half-life for recent event counts |
| `baseline_half_life_ms` | `0` (`10x` fast) | Slow EWMA half-life for surge baseline |
| `item_rate_threshold` | `5.0` | Minimum decayed item lower count for Stage 1 elevation |
| `surge_mode` | `BISHFPM_SURGE_BURST` | Burst mixture (`BURST`), share ratio (`SHARE`), velocity ratio (`VELOCITY`), or disabled (`NONE`) |
| `item_surge_ratio` | `2.0` | Minimum fast/slow ratio for `SHARE`/`VELOCITY` modes (unused in `BURST`/`NONE`) |
| `min_itemset_order` / `max_itemset_order` | `2` / `128` | Coalesced pattern sizes to track |
| `min_pattern_rate` | `5.0` | Minimum decayed pattern lower count for an alert |
| `promotion_fraction` | `0.20` | Minimum pattern share within its group (also derives the default `BURST` Stage 1 bar) |
| `closure_ratio` | `0.90` | Suppress smaller intersections when a superset matches (`0.0` disables) |
| `trigger_cooldown_ms` | `10000` | Minimum time between alerts for the same pattern |
| `facet_delimiter` | `'='` | Facet prefix separator for per-facet FSS summaries (`'\0'` = single facet) |
| `max_facets_per_group` / `facet_capacity` | `64` / `32` | Per-group facets and top-k entries per facet |
| `intersection_capacity` / `max_intersections_per_event` | `128` / `16` | Shadow index size and per-event intersection cap |
| `enable_genitor_inheritance` | `false` | Allow a newly tracked subset to use earlier support from a resident superset for alerts |
| `topk_k` | `64` | Resident pattern capacity per group (and cooldown sizing) |
| `max_memory_bytes` | `256 MiB` | Library allocation budget |

Counts decay over time; they are not events per second. Stage 1 gates omit
earlier pattern history. Input, order, and pattern-length limits reject
oversized events atomically. When `min_pattern_rate` is positive,
`item_rate_threshold` must not exceed it; for example, lowering
`min_pattern_rate` to `1` also requires lowering `item_rate_threshold` to `1` or
less. Constructors return `NULL` for invalid settings, an initial payload
requirement above `max_memory_bytes`, or allocation failure. The default
conservative memory mode requires the configured worst-case payload bound to fit
that budget; opt-in dynamic mode checks allocations as the engine grows instead,
rejecting events atomically if a required reservation is denied. See
[`include/bishfpm.h`](include/bishfpm.h) and [`docs/DESIGN.md`](docs/DESIGN.md)
for details.

### Experimental genitor inheritance

Suppose a burst starts with `{a,b,c,x}` and then loses `x`. Stage 2 may have
tracked only the larger pattern. Set `cfg.enable_genitor_inheritance = true;`
before creating the engine to let `{a,b,c}` use that earlier evidence when
it first enters the store. Ordinary intersections work with the option off.
Both intersection limits must be positive for inheritance to take effect.

In a callback, `pattern_rate`, `pattern_upper_bound` and `pattern_error`
still describe the store's evaluated updates. The engine adds
`inherited_lower_bound` to `pattern_rate` to get `effective_pattern_rate`,
which drives alert thresholds, share, lift and suppression. A callback can
therefore fire with `pattern_rate` below `min_pattern_rate`. The
[design guide](docs/DESIGN.md#genitor-inheritance) explains how evidence
decays and when it can be lost.

SS, FSS, USS, WavingSketch and the exact store example support this option.
HeavyKeeper ignores it because its raw estimates cannot establish earlier
matching support. Dense overlaps can increase both processing time and repeat
alerts; pair this option with a positive `subsumption_ratio` when overlapping
variants are expected, and compare workloads with `./t/00util/bench_genitor`
before enabling it.

**Upgrading to 0.4** requires rebuilding consumers and plugins against the new
headers. The layouts of `bishfpm_config_t` and `bishfpm_trigger_t` have grown.

## Choosing a store

All streaming engines share the same two-stage wide coalescing pipeline and
canonical text pattern representation (`<= BISHFPM_MAX_PATTERN_LEN`). The
store's capabilities determine what evidence is available for alerts. Additional
backends integrate through the optional v2 descriptor API.

- **Space-Saving (`BISHFPM_STORE_SS`, default):** Deterministic min-counter
  replacement with certified resident lower/upper bounds and compactable
  variable-length string storage.
- **Filtered Space-Saving (`BISHFPM_STORE_FSS`, experimental):** Adds a decayed
  sketch filter before admission to reduce heap churn and provide certified
  absent-key upper bounds.
- **HeavyKeeper (`bishfpm_heavykeeper_store`, experimental):** Fingerprint
  sketch with probabilistic exponential-decay collisions and wall-clock decay.
  Explicitly opts into uncertified heuristic estimates (`known = 0`, bounds
  `[0, +infinity]`). Default `decay_base` is `0.95`. See
  [`examples/heavykeeper.c`](examples/heavykeeper.c).
- **Unbiased Space-Saving (`bishfpm_uss_store`, experimental):** Randomized
  weighted Space-Saving with EWMA decay. Estimates discover identities while
  alerts use matching-update evidence since admission. See
  [`examples/uss.c`](examples/uss.c).
- **WavingSketch (`bishfpm_wavingsketch_store`, experimental):** Bucket-local
  heavy cells coupled with a signed wave counter, using matching-update evidence
  for alerts. See [`examples/wavingsketch.c`](examples/wavingsketch.c).

```mermaid
flowchart TD
    A["bishfpm two-stage wide engine<br/>FSS facets + CICLAD intersections"] --> SS["Space-Saving<br/>Default store<br/>Certified resident bounds"]
    A --> GFSS["Filtered Space-Saving<br/>Experimental<br/>Certified resident + absent bounds"]
    A --> WS["WavingSketch plugin<br/>Experimental<br/>Bucket-local heavy cells + evidence"]
    A --> USS["USS plugin<br/>Experimental<br/>Randomized weighted estimates + evidence"]
    A --> HK["HeavyKeeper plugin<br/>Experimental<br/>Uncertified heuristic estimates"]

    style SS fill:#d9ead3,stroke:#38761d
```

| Store | Constructor | Use it for |
| --- | --- | --- |
| `BISHFPM_STORE_SS` | `bishfpm_create` / `bishfpm_create_with_options` | Default certified pattern store for wide coalesced itemsets |
| `BISHFPM_STORE_FSS` | `bishfpm_create_with_options` | Experimental sketch-filtered store with certified absent-key bounds |
| `bishfpm_heavykeeper_store` | `bishfpm_create_with_store` | Experimental text HeavyKeeper; explicitly heuristic alerts and estimates |
| `bishfpm_uss_store` | `bishfpm_create_with_store` | Experimental weighted Unbiased Space-Saving; evidence-backed alerts |
| `bishfpm_wavingsketch_store` | `bishfpm_create_with_store` | Experimental weighted EWMA WavingSketch; evidence-backed alerts |
| `bishfpm_pair_counter_t` | `bishfpm_pair_counter_new` (`bishfpm_lowlevel.h`) | Standalone exact pair counter over a fixed vocabulary, without decay or alerts |

Built-in stores use `topk_k` for resident pattern capacity. With
`bishfpm_create_with_options`, select `BISHFPM_STORE_SS` with `sketch_width = 0`
or `BISHFPM_STORE_FSS` with `sketch_width` from `1` through `2^24`. See
[General-store FSS and dynamic memory options](docs/DESIGN.md#general-store-fss-and-dynamic-memory-options)
for an example.

## Build and check

```sh
make -j2 all         # Libraries, examples, tests, and benchmarks
make ci             # Regression tests and installed C/C++ consumer checks
make sanitize       # Address and undefined-behavior checks with Clang
make clean          # Remove sanitizer-instrumented objects and libraries
make -j2 all        # Restore a normal build before benchmarks or installation
make fuzz-smoke     # Bounded fuzz run with Clang
make bench          # Microbenchmarks, counter-store quality, and wide-event bench
make install PREFIX=/usr/local
```

Tests require Perl's `prove`. `make ci` also requires a C++ compiler,
`pkg-config`, and binutils (`nm` and `readelf`). Sanitizer and fuzz targets
require Clang with the corresponding sanitizer runtimes. `make sanitize` reuses
the normal object and archive paths, so clean and rebuild afterward before using
normal build targets.

`examples/stream_tsv` reads timestamp (seconds), group, and item columns. Sample
streams are in `data/`. Run `./examples/stream_tsv data/sample_storefronts.tsv`
to see one hour of five storefronts sharing an engine: steady traffic across all
five storefronts stays silent, while short bursts trigger three clean alerts
covering the florist red-tulip waves (`item=red_tulips, ship_country=DK` and
`campaign=weekend, item=red_tulips, ship_country=DK`) and the toy storefront
surge (`channel=live_stream, device=mobile, item=labubu_doll, ship_country=KR`).
Run `./t/00util/bench_wide` to benchmark 36-field wide events with 9-item bursts
across all five pattern stores. Run `./t/00util/bench_genitor` for a paired
SS/FSS comparison with Stage 1 enabled. It reports burst recall, time to first
alert, exact shared-pattern recall and latency, extra alerts, candidate counts
and throughput. See [benchmark definitions](docs/DESIGN.md#measuring-inheritance).

`examples/stream_tsv` schedules pruning only after accepted records, so rejected
timestamps cannot expire valid history. Applications that need to reclaim
capacity while ingestion is blocked must schedule maintenance independently
before retrying.

## Validation

Development testing has used two public datasets:

- [Kosarak](https://cs.rpi.edu/~zaki/Workshops/FIMI/data/), anonymized
  clickstream transactions, to exercise varied basket widths and pattern
  recovery.
- [LANL authentication events](https://lanl.ma.ic.ac.uk/data/cyber1/), from the
  Comprehensive, Multi-Source Cyber-Security Events dataset, to exercise
  temporal behavior, group and vocabulary growth, and retention and notification
  policies.

The bundled `make ci` checks use synthetic streams, including independent
long-double count oracles for checking certified count bounds and controlled
cases for 36-field wide bursts, surge modes, CICLAD intersections, closure and
subset suppression, late input, pruning, OOM/rollback atomicity, and rejection.
`make bench` includes counter-store comparisons against exact reference counts
and `./t/00util/bench_wide` across all five stores. Dataset replay harnesses and
the datasets themselves are not included in this release.

Count recovery and notification delivery are separate measures. These checks do
not establish fraud or anomaly detection accuracy.

## Custom pattern stores

`bishfpm_store_plugin.h` provides an opt-in, versioned v2 descriptor API
(`BISHFPM_STORE_ABI_V2`) through `bishfpm_create_with_store`. Backends store
canonical text itemsets, own typed cloned configuration, reserve capacity on
post-Stage-1 coalesced events, report certified bounds or heuristic estimates,
and allocate through the host memory ledger. Built-in stores retain direct
dispatch. See [`docs/STORE_PLUGINS.md`](docs/STORE_PLUGINS.md) and
[`examples/store_plugin.c`](examples/store_plugin.c).

## Further reading

- [`docs/DESIGN.md`](docs/DESIGN.md): two-stage architecture, time, counts, callbacks, limits, and memory modes.
- [`docs/STORE_PLUGINS.md`](docs/STORE_PLUGINS.md): writing a custom v2 pattern store plugin.
- [`docs/PRIOR_ART.md`](docs/PRIOR_ART.md): inherited techniques and comparison scope.
- [`include/bishfpm_lowlevel.h`](include/bishfpm_lowlevel.h): standalone counters (`bishfpm_pair_counter_t`), top-k stores, rates, and arenas.

MIT licensed; see `LICENSE`.
