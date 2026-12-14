# Testing

Covers: `tests/lib/check.h`, `tests/lib/faulty_executor.c`, `tests/lib/faulty_executor.h`, `tests/lib/io_world.c`, `tests/lib/io_world.h`, `tests/lib/memory.c`, `tests/lib/memory.h`, `tests/lib/memory_cluster.c`, `tests/lib/memory_cluster.h`, `tests/lib/pure_executor.c`, `tests/lib/pure_executor.h`, `tests/lib/random.c`, `tests/lib/random.h`
Contract: `tests/README.md` (the layers, their conventions and the scheduler profiles)
Tests: `tests/unit/memory.c`, `tests/unit/memory_watch.c`, `tests/unit/random.c`, `tests/unit/faulty_executor.c`

Status: not yet migrated. The rest of the test design is still in
`docs/io-design.md` section 9 "Simulation and testing" and in
`docs/io-implementation.md` section 9 "Testing plan". The sections below
hold the validation of the core.

## Work sequence

The core's features build on each other in this order, and a change to the
core is re-validated in the same order:

1. Structural validation, checked arena planning, operation and lease
   ownership, bounded event and effect scheduling, failure diagnostics, and
   shutdown.
2. The deterministic in-memory host: immutable indexed storage revisions,
   crash durability, snapshots, application execution, and queued transport
   effects.
3. Normal replication, storage prerequisites, batched application, and
   persistent client duplicate suppression.
4. View change, immutable history transfer, catch-up, and restart recovery.
5. Checkpoint capture, installation and publication, replay, retention, and
   reclamation.
6. Epoch handoff, nonvoting warm-up, witnesses, and role changes.
7. Linearizable and causal read barriers, and cross-feature lifecycle
   integration.
8. Reproducible fault campaigns, focused regressions, runnable examples,
   performance measurements, documentation, and the build checks.

## Validation obligations

Safety is checked after each simulated action. Eventual progress is checked
once faults cease and fair delivery and execution resume, within the failure
model of `tests/README.md` "Seeded cluster scheduler". A seeded run prints
its seed and configuration before it executes; its trace names nodes,
queues and effects by stable indices and uses no process addresses or
wall-clock inputs, so its replay command reproduces it exactly.

The fault matrix includes message loss, duplication and reordering;
partitions; concurrent view changes and recovery; crashes at storage and
snapshot boundaries; reordered effect completions; stale read rounds;
disjoint epoch handoff; witness promotion and demotion; cache eviction;
maximum payloads; small capacities; numeric limits; malformed input; and
shutdown under saturation. Regression tests keep minimal reproductions of
the failures found.

The compiler, sanitizer, static-analysis and distribution checks of
`docs/development.md` are part of validation. The benchmark
(`tests/benchmark/README.md`) reports its configuration and times only
`vsr_step`, apart from the deliberately instrumented in-memory host.

## Campaigns

`tests/fuzzy/cluster` runs as a campaign when given a trailing `SEEDS`
argument (`tests/README.md` "Seeded cluster scheduler"): it prints the
header and replay command of each failing seed and a pass/fail summary, and
exits nonzero on any failure. Replay one seed with `trace` in place of
`quiet`.

`make check` runs `tests/fuzzy/cluster` (32 seeds, profile 0) and
`tests/fuzzy/cluster_extended` (16 seeds, profile 93: every flag but `2`
and `32`). The campaigns below exercise flags `2` and `32`, and more seeds
and steps, outside `make check` to bound its time. Rerun them, from a build
directory, after a change to the core (`src/*.c`):

| Command (`./tests/fuzzy/cluster ...`) | Seeds |
| --- | --- |
| `1 1 600 quiet 127 200` | 200 |
| `1 1 2000 quiet 127 32` | 32 |
| `1 1 600 quiet 34 100` | 100 |
| `1 1 2000 quiet 2 32` | 32 |
| `1 1 600 quiet P 32` for `P` in 2, 3, 32, 127 | 32 each |
| `1000 1 600 quiet P 1000` for `P` in 2, 3, 6, 7 | 1000 each |
| `1 1 2000 quiet P 150` for `P` in 6, 7 | 150 each |

A failing seed becomes a regression test. Until one fixes it, it is an open
record (`docs/design/README.md` "Open problems").

## Coverage of the validation matrix

The matrix combines the last paragraph of `DESIGN.md` "Memory, scheduling,
and failure" with the fault matrix above. "Scheduler" is
`tests/fuzzy/scenario.c` with its profile flags. The host oracles of
`tests/lib/memory_cluster.c` (graph immutability, lease release, STOPPED
accounting, fence exclusion, read-fence bounds, offer equality, effect
prerequisites, the cluster-wide execution table) run on every action of
every scheduler run and integration test.

| Obligation | Coverage | Where |
| --- | --- | --- |
| Message loss, duplication, reordering | Covered | Scheduler, every profile (`drop`, `duplicate`, `deliver` actions) |
| Partitions | Covered | Scheduler flag `4` |
| Concurrent view changes and recovery; recovery during view change | Covered | Scheduler flag `8` (crashes in VIEW_CHANGE, RECOVERING, TRANSITIONING, up to `f` down); `view_change_edges` (`recovering_primary`, `restart_while_recovering`, `skew_and_interrupt`); `transitions`; regressions `review_epoch_recovery_vote`, `epoch_announcement_recovery` |
| Crash injection at transaction and checkpoint boundaries | Covered | `lifecycle` `append_crashes` (crash before the STORE executes, after it is readable but unacknowledged, after it is durable but unacknowledged) and `snapshot_crashes` (four stages around CAPTURE and SNAPSHOT_SYNC); scheduler crashes at any action, with the host discarding non-durable revisions and snapshots (`mem_store_crash`) |
| Reordered effect completions | Covered | Scheduler separates `execute` from `complete` and picks effects at random; `normal_contract` `reversed_stores` |
| Stale read rounds and read probes | Covered | Scheduler flag `64` with the `check_read_fence` oracle; `reads` (`quorum_and_application_fence`, `backup_causal_and_deadline`) |
| I/O faults | Covered | Scheduler flag `16`; `lifecycle` `failure_matrix` (every operation with every status); `failures`; `checkpoints` `capture_retry_and_stop` |
| Disjoint epoch handoff | Covered | `epochs` `disjoint`; `examples/epochs`; scheduler flag `32` (disjoint successor of warmed learners) |
| Witness promotion and demotion | Covered | `epochs` `promotion` and `same_members` (the demoted member keeps its donor image and executes nothing as a witness); scheduler flag `32` role swap |
| Demotion during disjoint handoff | Partially | Separate proposals only (`open/test-demotion-in-disjoint-handoff`) |
| Duplicate CHECK_EPOCH requests across redirects | Covered | Scheduler flag `32` (`CHECK_EPOCH` resubmitted with the same identity through redirects, `certified`/`uncertified` oracle); `epochs` `same_members`; `clients` `routing` |
| Cache eviction | Covered | `client_cache_entries = 1` in `replication`, `normal_contract`, `epochs`, `clients`, `capture`, `checkpoints`, `failures`; scheduler varies client and log cache sizes; `offers` `eviction`; regressions `pressure_reload`, `lagging_reload` |
| Maximum-size commands and manifests under completion backpressure | Covered | `clients` `payload_backpressure` (maximum commands with APPLY held); `audit` `exact_apply_reservation`; `capture` `manifest_at_limits`; scheduler flag `2` |
| Maximum-size results | Partially | The planner reserves `batch_entries * result_bytes` (`api_contract`, `unit/layout`); no result fills `result_bytes` (`open/test-maximum-size-results`) |
| Small capacities | Covered | `normal_contract` `minimum_capacity`, `lagging_peers_minimum_cache`; scheduler flag `2` (exact minimum lease and payload budgets), one to sixteen operations, `work_per_step` 1..16, output capacity 1..4 |
| Numeric limits | Covered | `unit/validate`, `unit/layout`, `api_contract` (`UINT64_MAX` limits and timeouts); `view_change_edges` `view_domain_exhausted`; `failures` and `unit/runtime` (`VSR_FAILURE_EXHAUSTED`) |
| Malformed input | Covered | `unit/validate`; `fuzzy/validation` under `make fuzz`; `api_contract`; `lifecycle` `completion_validation` |
| Shutdown under saturation | Covered | `lifecycle` `stop_under_saturation`; `api_contract` `test_backpressure_stop`; `offers` `stop_while_serving` |
| Ownership accounting under small arenas and saturated queues | Covered | Host oracles on every step (`outstanding_ops`/`outstanding_leases`, lease release, STOPPED accounting); `api_contract` `test_ownership`, `test_backpressure_release`; `offers` `saturation`; scheduler flag `2` |
| Checkpoint restore with a suffix larger than one transaction | Covered | `checkpoints` (retained suffix exceeding cache and transaction size, both policies, restart in durable mode); `transitions` `interrupted_transfer_preserves_suffix` |
| Storage prerequisites and buffer immutability | Covered | Host audit at issuance (`action_prerequisites`) and `check_graphs` on every action |
| Measurement of allocation, throughput, and latency | Partially | `make benchmark` reports arena bytes, step counts, core nanoseconds per request, and p50/p99 step latency; CI does not run it (`open/test-core-measurement`) |
| Measurement of copying and cache behavior | Not covered | `open/test-core-measurement` |
| Large commands with small manifests | Covered | The scheduler's default sizes: 1024-byte commands and results, 64-byte manifests |
| Small commands with large manifests | Not covered | `open/test-size-configuration-campaigns` |
