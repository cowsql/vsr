# Contracts: the decision records

Binding for every change of the `decisions` goal. The plan is
`design-docs-tree.md` beside this file (decision 5, "Layout rules" 4 and 5,
"Record formats"); `docs/design/README.md` "Decisions" in the checkout gives
the same format.

## 1. Record format

`docs/design/decisions/<slug>.md`, one per row of the map in section 3:

```text
# <the decision as it stands, one line, present tense>

Governs: `<first path>`, `<more paths>`
Formerly: io-design 36, 69

<the decision as it stands now>

Why: <the reasons>

Rejected: <the alternatives, and why each lost>
```

- The slug and the first `Governs:` path are fixed by the map. Add more
  `Governs:` paths: the files whose comments cite any of the record's old
  numbers today, and any other file the decision constrains. Every path
  must exist.
- `Formerly:` is exactly the map's numbers, ascending, as
  `Formerly: io-design N, M, K`. Never write the word "decision" before a
  number anywhere in a record: `git grep -nE '[Dd]ecisions? [0-9]'` must
  find nothing in `docs/design/decisions/`.
- Each record is at most 8 KiB (8192 bytes). Condense; don't concatenate
  rows. If a record can't fit, ask before splitting it.
- Current form: the text says what holds after every later row of the
  log, never "amended by" or history. Rows filed in the record are merged
  into it. Rows in the "Also reflects" column are filed in another record,
  but change this one: state this record's part as they left it and cite
  their record. A wholly replaced row (5, 13, 47) keeps only its
  rejected alternatives, in its replacement's `Rejected:`.
- A record that mentions another old decision cites its record as
  `decisions/<slug>` (from section 3), never a number. "50's residual"
  becomes "the residual of decisions/durable-floor".
- Sources: `docs/io-design.md` section 10 (the log, lines 921 to 1066),
  and the sections it names. Write from the log; don't check the code. The
  I/O goals that follow correct records against the code.

## 2. Citation rewrite

- Every `decision N`, `Decision N`, `decisions N and M`, `decisions N, M
  and K` (also wrapped across a comment line) becomes `decisions/<slug>`
  for each number's slug in section 3. Numbers with one slug collapse to
  one citation ("decisions 54 and 127" is `decisions/pool-shares`).
- Keep the sentence grammatical: "decision 50 exists to" may become
  "decisions/durable-floor exists to" or "the durable floor
  (decisions/durable-floor) exists to". Rewrap comments to the file's
  width.
- Comments only. No code, no behaviour.
- Excluded: `docs/io-design.md`, `docs/io-implementation.md`,
  `docs/design/draft/`, and `docs/handover/`, `docs/changes.md`,
  `docs/implementation.md` (the `history` goal deletes them).

## 3. The map

Old number(s), slug, first `Governs:` path (its area owns the record),
and rows filed elsewhere that this record must reflect.

| Formerly | Slug | First Governs | Also reflects |
| --- | --- | --- | --- |
| 1 | executor-is-the-seam | include/vsr-io.h | |
| 2 | multi-group-api-shape | include/vsr-io.h | |
| 3 | no-application-callbacks | include/vsr-io.h | |
| 4 | application-owns-authentication | src/io/link.c | |
| 5, 52, 53, 104 | io-uring-baseline | src/io/uring.c | |
| 6 | files-only-store | src/io/store.c | |
| 7 | sans-io-application-mode | include/vsr-sim.h | |
| 8 | runtime-executor-indirection | include/vsr-io.h | |
| 9 | separate-sim-header | include/vsr-sim.h | |
| 10 | single-thread-sim | src/sim/world.c | |
| 11 | application-owns-its-files | include/vsr-io.h | |
| 12 | no-client-facing-surface | include/vsr-io.h | |
| 13, 39 | no-splice | src/io/stream.c | |
| 14 | helpers-deferred | include/vsr-io.h | 29, 55 |
| 15 | store-completes-before-write | src/io/store.c | |
| 16 | single-packed-write-path | src/io/store.c | |
| 17 | client-table-files | src/io/snapshot.c | 43 |
| 18 | recovery-by-full-scan | src/io/store.c | |
| 19 | remote-owned-client-identities | include/vsr-client.h | |
| 20 | client-lanes | include/vsr-client.h | |
| 21 | client-header-is-bookkeeping | include/vsr-client.h | |
| 22 | topology-aware-clients | include/vsr-client.h | |
| 23 | deferred-features | include/vsr-io.h | 134 |
| 24 | frame-fits-one-slab | src/io/codec.c | |
| 25 | raw-socket-addresses | src/io/link.c | |
| 26 | caller-owned-listeners | src/io/link.c | 72 |
| 27 | max-clients-admission | src/io/loop.c | 44, 128 |
| 28 | link-status-query | src/io/link.c | |
| 29 | send-memory-and-lent-slabs | src/io/pool.c | 54 |
| 30 | cross-engine-wakeup | include/vsr-io.h | |
| 31 | sim-splits-segments | src/sim/net.c | |
| 32 | one-library-archive | include/vsr-io.h | 52 |
| 33 | blocks-never-rewritten | src/io/store.c | |
| 34, 116 | log-format | src/io/store.c | |
| 35, 78, 111, 112 | freeing-floor | src/io/store.c | |
| 36, 69 | tail-ring | src/io/store.c | |
| 37 | max-record-bytes | src/io/store.c | |
| 38, 138 | send-flag-rule | src/io/link.c | |
| 40 | deadline-set | src/io/deadline.c | |
| 41 | carrier-link-rule | src/io/link.c | |
| 42 | message-and-load-leases | src/io/replica.c | 79, 127 |
| 43, 120 | joint-snapshot-ops | src/io/snapshot.c | 118 |
| 44 | admission-in-flight-flag | src/io/store.c | 131 |
| 45 | executor-contract-conformance | src/io/uring.c | 61, 66, 133 |
| 46 | io-test-plan | tests/lib/io_world.c | |
| 47, 51, 79 | one-client-record-version | src/io/store.c | |
| 48 | recovery-successor-rule | src/io/store.c | 88 |
| 49 | detach-and-close | src/io/engine.c | 130 |
| 50, 88, 114, 124 | durable-floor | src/io/store.c | 112, 126 |
| 54, 127 | pool-shares | src/io/pool.c | 61 |
| 55 | client-open-and-counter | src/client/client.c | |
| 56 | stream-inactivity-timeout | src/io/stream.c | 97 |
| 57, 92 | stray-store-files | src/io/store.c | |
| 58 | executor-close-and-unregister | src/io/uring.c | |
| 59 | sim-errors-and-advance | include/vsr-sim.h | |
| 60 | deadline-tie-break | src/io/deadline.c | |
| 61 | pool-review-rules | src/io/pool.c | |
| 62 | zero-copy-completion-count | src/io/uring.c | |
| 63 | client-redirect-judgement | src/client/client.c | |
| 64 | stale-request-closes-lane | src/client/client.c | |
| 65 | executor-conformance-cases | src/io/uring.c | |
| 66 | ring-memory-is-the-kernels | src/io/uring.c | |
| 67 | engine-kernel-limits | src/io/engine.c | 135 |
| 68 | executor-review-rules | src/io/uring.c | |
| 70, 125 | no-split-writes | src/io/store.c | |
| 71, 115 | recover-missing-log | src/io/store.c | |
| 72, 135 | link-descriptor-takeover | src/io/link.c | |
| 73 | authorization-and-dial | src/io/link.c | |
| 74, 137 | engine-kernel-for-links | src/io/engine.c | 135 |
| 75 | message-refusals | src/io/link.c | |
| 76, 139 | held-runs | src/io/link.c | |
| 77 | index-apply | src/io/store.c | |
| 80, 113, 121 | base-files | src/io/store.c | |
| 81 | retained-begin | src/io/store.c | |
| 82 | send-build-ring | src/io/link.c | |
| 83, 136 | send-queue-rules | src/io/link.c | |
| 84 | stream-links | src/io/link.c | |
| 85 | tcp-nodelay | src/io/link.c | |
| 86 | own-identity-refused | src/io/link.c | |
| 87 | closing-link-cancels | src/io/link.c | |
| 89, 110 | recovery-flush-and-resume | src/io/store.c | 116 |
| 90 | base-file-at-recovery | src/io/snapshot.c | 121 |
| 91 | recovered-row-deep-copy | src/io/store.c | 105 |
| 93, 100 | stream-handles-and-op-ids | src/io/stream.c | 102 |
| 94 | stream-op-leases | src/io/stream.c | |
| 95 | stream-write-queue | src/io/stream.c | |
| 96 | stream-close-order | src/io/stream.c | |
| 97, 101, 102 | stream-early-ends | src/io/stream.c | |
| 98 | snapshot-stream-hooks | src/io/snapshot.c | |
| 99 | paused-stream-receive | src/io/link.c | 139 |
| 103 | caller-file-slots | src/io/stream.c | |
| 105 | snapshot-op-leases | src/io/snapshot.c | |
| 106, 117 | snapshot-base-slot | src/io/snapshot.c | |
| 107, 119 | snapshot-sync-and-drop | src/io/snapshot.c | |
| 108 | snapshot-serving | src/io/snapshot.c | |
| 109, 118, 122, 123 | snapshot-fetch | src/io/snapshot.c | |
| 126 | older-row-client-table | src/io/store.c | |
| 128 | caller-event-rings | src/io/loop.c | |
| 129 | step-loop | src/io/loop.c | 136 |
| 130 | replica-life-cycle | src/io/replica.c | |
| 131 | routing-details | src/io/loop.c | |
| 132 | ready-made-loop | src/io/loop.c | |
| 133 | pure-engine-primitives | src/io/engine.c | |
| 134 | engine-entropy | src/io/engine.c | |

104 records. Every number from 1 to 139 is in exactly one `Formerly`
cell.

Notes on the folds:

- 52 and 53 replace 5 together; 104 amends 53. 52 also amends 32:
  `one-library-archive` says `libvsr.a` depends on libc alone.
- 39 supersedes 13; 51 supersedes 47 and 79 extends 51.
- 88 refines 48 and 50: its floor half is in `durable-floor`, and
  `recovery-successor-rule` states the chain's end and the abandoned
  successor as 88 left them.
- 112 amends 35 and 78; 111 amends 78; all are in `freeing-floor`.
- 127 amends 42 and 54: filed in `pool-shares`;
  `message-and-load-leases` states what a lease-held slab counts.
- 135 amends 72 and 74: filed in `link-descriptor-takeover`;
  `engine-kernel-for-links` says `vsr_io_engine_install` is gone.
- 136 amends 83 and 129: filed in `send-queue-rules`.
- 139 amends 76 and 99: filed in `held-runs`.
- 102 amends 93 and 97: filed in `stream-early-ends`.
- 118 refines 43 and 109: filed in `snapshot-fetch`.
- 121 amends 80 and 90: filed in `base-files`.
- 133 amends 45's asynchronous listener rule and 66 its `NO_MMAP` choice;
  both keep their own records, and `executor-contract-conformance` states
  45 as they left it.
- The plan's example puts 42 with 36 and 69. The log has 69 amend 36
  alone, and 42 (leases) is amended by 127 (pool shares), so 42 keeps its
  own record.
