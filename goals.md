## audit-core-state: Audit the core docs for the step loop, validation and reads
The plan is `drift-audit.md` in your documents. Follow "How each goal
audits" for `docs/design/core/overview.md`, `core/validate.md` and
`core/reads.md`, their covered files (their `Covers:` lines), and the
decision and open records they own.

This is a review by fresh eyes: read each covered file whole, and check
every sentence of the docs against it. Don't trust what a doc says because
it was checked before.

Don't edit what you don't own (see the plan), and change no code but its
comments.

Your result has an `Asked:` block with:

- for each doc and record you changed, what was false or missing and what
  it says now, one line each;
- the records you added or deleted, and why;
- the three most serious drifts you found;
- what you found in files you don't own, under `Left:`.

Checks: `tools/docs check` passes.

## audit-core-replication: Audit the core docs for replication and state transfer
As goal `audit-core-state` says, for `docs/design/core/replication.md` and
`core/transition.md`. Their covered files are about 4,200 lines.

## audit-core-lifecycle: Audit the core docs for checkpoints and epochs
As goal `audit-core-state` says, for `docs/design/core/checkpoint.md` and
`core/epochs.md`.

## audit-io-network: Audit the I/O docs for the codec, links and streams
As goal `audit-core-state` says, for `docs/design/io/codec.md`,
`io/link.md` and `io/stream.md`.

## audit-io-storage: Audit the I/O docs for the store and snapshots
As goal `audit-core-state` says, for `docs/design/io/store.md`,
`io/store-format.md` and `io/snapshot.md`. `io/store-format.md` covers no
files: check it against the store code that reads and writes the format.

## audit-io-engine: Audit the I/O docs for the engine and io_uring executor
As goal `audit-core-state` says, for `docs/design/io/overview.md`,
`io/engine.md` and `io/uring.md`.

## audit-sim-client: Audit the docs for the simulation, client and test harnesses
As goal `audit-core-state` says, for `docs/design/sim.md`,
`docs/design/client.md` and `docs/design/testing.md`. For `testing.md`,
also check what it says about each test layer against `tests/` and
`Makefile.am`.

## audit-public: Audit the public documents against the code
The plan is `drift-audit.md` in your documents. This goal owns the public
documents:

- `README.md`, `DESIGN.md`, `docs/protocol.md` and `docs/vsr-api.md`;
- `docs/development.md`, `tests/README.md` and `examples/README.md`.

It owns no records and no header comments: the area goals own those.

Check every sentence of these documents against the code, the build
(`configure.ac`, `Makefile.am`) and CI (`.github/workflows/`). Correct what
is false, and add what a user of the library needs that the code does and
these documents don't say. Keep each document's role: they describe the
library to its users, and `docs/design/` holds the internals.

Change no code. Report what you find in files you don't own under `Left:`.

Your result has an `Asked:` block with:

- for each document you changed, what was false or missing and what it
  says now, one line each;
- the three most serious drifts you found;
- what you found in files you don't own, under `Left:`.

Checks: `tools/docs check` passes.
